cmake_minimum_required(VERSION 3.20)
project(titan-browser VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WEBKIT REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(SOUP3 REQUIRED IMPORTED_TARGET libsoup-3.0)

find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)

add_executable(titan-browser
    src/main.cpp
    src/app_config.cpp
    src/database.cpp
    src/lethe_manager.cpp
    src/adblock.cpp
    src/internal_pages.cpp
    src/tab_bar.cpp
    src/omnibox.cpp
    src/browser_tab.cpp
    src/browser_window.cpp
)

target_include_directories(titan-browser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(titan-browser PRIVATE
    PkgConfig::WEBKIT
    PkgConfig::GTK3
    PkgConfig::SQLITE3
    PkgConfig::SOUP3
    nlohmann_json::nlohmann_json
    Threads::Threads
)

target_compile_options(titan-browser PRIVATE
    -Wall -Wextra -Wpedantic
    -Wno-deprecated-declarations
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)

install(TARGETS titan-browser RUNTIME DESTINATION bin)
install(FILES assets/titan-browser.desktop DESTINATION share/applications)
install(FILES assets/titan-browser.svg DESTINATION share/icons/hicolor/scalable/apps)

