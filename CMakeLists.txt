cmake_minimum_required(VERSION 3.25)

project(WikiExplorer VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
include(CTest)

set(FETCHCONTENT_UPDATES_DISCONNECTED ON CACHE BOOL "" FORCE)

# ---------------------------------------------------------------------------
# Strict project warning interface (applied ONLY to first-party targets)
# ---------------------------------------------------------------------------
add_library(wiki_warnings INTERFACE)
if(MSVC)
    target_compile_options(wiki_warnings INTERFACE /W4 /WX /permissive-)
else()
    target_compile_options(wiki_warnings INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
        -Werror
    )
endif()

# ---------------------------------------------------------------------------
# Project-local dependencies via FetchContent (stored strictly in build/_deps)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    sqlite3_amalgamation
    URL https://sqlite.org/2025/sqlite-amalgamation-3500400.zip
    URL_HASH SHA256=1D3049DD0F830A025A53105FC79FD2AB9431AEA99E137809D064D8EE8356B032
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

add_library(sqlite3_static STATIC
    "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c"
)
target_include_directories(sqlite3_static PUBLIC
    "${sqlite3_amalgamation_SOURCE_DIR}"
)
target_compile_definitions(sqlite3_static PRIVATE
    SQLITE_ENABLE_FTS5=1
    SQLITE_OMIT_LOAD_EXTENSION=1
    SQLITE_THREADSAFE=1
    SQLITE_DEFAULT_MEMSTATUS=0
)
if(NOT MSVC)
    target_compile_options(sqlite3_static PRIVATE -w)
endif()

FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(
    pugixml
    GIT_REPOSITORY https://github.com/zeux/pugixml.git
    GIT_TAG v1.16
    GIT_SHALLOW TRUE
)
set(PUGIXML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(pugixml)
if(TARGET pugixml-static AND NOT MSVC)
    target_compile_options(pugixml-static PRIVATE -w)
elseif(TARGET pugixml AND NOT MSVC)
    target_compile_options(pugixml PRIVATE -w)
endif()

FetchContent_Declare(
    bzip2_src
    URL https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
    URL_HASH SHA256=AB5A03176EE106D3F0FA90E381DA478DDAE405918153CCA248E682CD0C4A2269
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(bzip2_src)

add_library(bz2_static STATIC
    "${bzip2_src_SOURCE_DIR}/blocksort.c"
    "${bzip2_src_SOURCE_DIR}/huffman.c"
    "${bzip2_src_SOURCE_DIR}/crctable.c"
    "${bzip2_src_SOURCE_DIR}/randtable.c"
    "${bzip2_src_SOURCE_DIR}/compress.c"
    "${bzip2_src_SOURCE_DIR}/decompress.c"
    "${bzip2_src_SOURCE_DIR}/bzlib.c"
)
target_include_directories(bz2_static PUBLIC
    "${bzip2_src_SOURCE_DIR}"
)
if(NOT MSVC)
    target_compile_options(bz2_static PRIVATE -w)
endif()

FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(Catch2)
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# ---------------------------------------------------------------------------
# Qt 6 & OpenMP
# ---------------------------------------------------------------------------
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets OpenGL OpenGLWidgets Concurrent Svg)
find_package(OpenMP)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# ---------------------------------------------------------------------------
# Windows MinGW / Qt DLL isolation (avoids MSYS2 UCRT64 PATH contamination)
# ---------------------------------------------------------------------------
get_filename_component(WIKI_COMPILER_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
get_target_property(WIKI_QT6_CORE_LOC Qt6::Core IMPORTED_LOCATION_RELEASE)
if(NOT WIKI_QT6_CORE_LOC)
    get_target_property(WIKI_QT6_CORE_LOC Qt6::Core IMPORTED_LOCATION)
endif()
if(WIKI_QT6_CORE_LOC)
    get_filename_component(WIKI_QT_BIN_DIR "${WIKI_QT6_CORE_LOC}" DIRECTORY)
else()
    set(WIKI_QT_BIN_DIR "${Qt6_DIR}/../../../bin")
endif()
get_filename_component(WIKI_QT_ROOT_DIR "${WIKI_QT_BIN_DIR}" DIRECTORY)
set(WIKI_QT_PLUGINS_DIR "${WIKI_QT_ROOT_DIR}/plugins")
find_program(WIKI_WINDEPLOYQT_EXE windeployqt HINTS "${WIKI_QT_BIN_DIR}")

function(wiki_deploy_runtime_deps target_name deploy_qt_gui)
    if(WIN32 AND MINGW)
        foreach(dll_name IN ITEMS
            libgcc_s_seh-1.dll
            libstdc++-6.dll
            libwinpthread-1.dll
            libgomp-1.dll
        )
            if(EXISTS "${WIKI_COMPILER_BIN_DIR}/${dll_name}")
                add_custom_command(TARGET ${target_name} POST_BUILD
                    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${WIKI_COMPILER_BIN_DIR}/${dll_name}"
                        "$<TARGET_FILE_DIR:${target_name}>"
                    VERBATIM
                )
            endif()
        endforeach()

        if(deploy_qt_gui AND WIKI_WINDEPLOYQT_EXE)
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND "${WIKI_WINDEPLOYQT_EXE}"
                    --no-translations
                    --no-opengl-sw
                    "$<TARGET_FILE:${target_name}>"
                VERBATIM
            )
            if(EXISTS "${WIKI_QT_PLUGINS_DIR}/platforms/qoffscreen.dll")
                add_custom_command(TARGET ${target_name} POST_BUILD
                    COMMAND "${CMAKE_COMMAND}" -E make_directory
                        "$<TARGET_FILE_DIR:${target_name}>/platforms"
                    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${WIKI_QT_PLUGINS_DIR}/platforms/qoffscreen.dll"
                        "$<TARGET_FILE_DIR:${target_name}>/platforms"
                    VERBATIM
                )
            endif()
        elseif(EXISTS "${WIKI_QT_BIN_DIR}/Qt6Core.dll")
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${WIKI_QT_BIN_DIR}/Qt6Core.dll"
                    "$<TARGET_FILE_DIR:${target_name}>"
                VERBATIM
            )
        endif()
    endif()
endfunction()

function(wiki_register_test test_target)
    add_test(NAME "${test_target}" COMMAND "${test_target}")
    if(WIN32 AND MINGW)
        set_tests_properties("${test_target}" PROPERTIES
            ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:${WIKI_QT_BIN_DIR};PATH=path_list_prepend:${WIKI_COMPILER_BIN_DIR};QT_PLUGIN_PATH=path_list_prepend:${WIKI_QT_PLUGINS_DIR}"
        )
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Pure C++23 Core Library (ZERO Qt, OpenGL, SQLite, or OS headers)
# ---------------------------------------------------------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/binary_codec.cpp")
    add_library(wiki_core STATIC
        src/core/binary_codec.cpp
        src/core/csr_graph.cpp
        src/core/structural_classifier.cpp
        src/core/graph_algorithms.cpp
        src/core/title_index.cpp
    )
    target_include_directories(wiki_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_core PUBLIC wiki_warnings)
    if(OpenMP_CXX_FOUND)
        target_link_libraries(wiki_core PUBLIC OpenMP::OpenMP_CXX)
    endif()
endif()

# ---------------------------------------------------------------------------
# Storage Library (wiki_core + Qt6::Core QFile::map + sqlite3_static + json)
# ---------------------------------------------------------------------------
if(TARGET wiki_core AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/storage/mapped_graph_store.cpp")
    add_library(wiki_storage STATIC
        src/storage/mapped_graph_store.cpp
        src/storage/article_database.cpp
    )
    target_include_directories(wiki_storage PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_storage
        PUBLIC
            wiki_core
            wiki_warnings
            Qt6::Core
            sqlite3_static
            nlohmann_json::nlohmann_json
    )
endif()

# ---------------------------------------------------------------------------
# Theme Library (shared between UI and theme unit tests)
# ---------------------------------------------------------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/theme/theme_palette.cpp")
    add_library(wiki_theme STATIC
        src/ui/theme/theme_palette.hpp
        src/ui/theme/theme_palette.cpp
        src/ui/theme/font_loader.hpp
        src/ui/theme/font_loader.cpp
        src/ui/theme/icon_loader.hpp
        src/ui/theme/icon_loader.cpp
        resources/fonts.qrc
        resources/icons.qrc
    )
    target_include_directories(wiki_theme PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_theme
        PUBLIC
            wiki_core
            wiki_warnings
            Qt6::Core
            Qt6::Gui
            Qt6::Svg
            nlohmann_json::nlohmann_json
    )
endif()

# ---------------------------------------------------------------------------
# Offline ETL Executable
# ---------------------------------------------------------------------------
if(TARGET wiki_storage AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/etl/main.cpp")
    add_executable(wiki_etl
        src/etl/xml_dump_reader.cpp
        src/etl/wikitext_converter.cpp
        src/etl/category_mapper.cpp
        src/etl/main.cpp
    )
    target_include_directories(wiki_etl PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_etl
        PRIVATE
            wiki_storage
            wiki_core
            wiki_warnings
            pugixml
            bz2_static
            nlohmann_json::nlohmann_json
    )
    if(OpenMP_CXX_FOUND)
        target_link_libraries(wiki_etl PRIVATE OpenMP::OpenMP_CXX)
    endif()
    wiki_deploy_runtime_deps(wiki_etl FALSE)
endif()

# ---------------------------------------------------------------------------
# Performance Benchmark Executable (spec.md Section 6)
# ---------------------------------------------------------------------------
if(TARGET wiki_storage AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/bench/wiki_bench.cpp")
    add_executable(wiki_bench
        src/bench/wiki_bench.cpp
    )
    target_include_directories(wiki_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_bench
        PRIVATE
            wiki_storage
            wiki_core
            wiki_warnings
    )
    wiki_deploy_runtime_deps(wiki_bench FALSE)
endif()

# ---------------------------------------------------------------------------
# Desktop UI Components & Runtime Executable
# ---------------------------------------------------------------------------
if(TARGET wiki_storage AND TARGET wiki_theme AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/reader/article_reader.cpp")
    add_library(wiki_ui_components STATIC
        src/ui/graph/spatial_index.hpp
        src/ui/graph/spatial_index.cpp
        src/ui/graph/touchpad_pan_backend.hpp
        src/ui/graph/graph_viewport.hpp
        src/ui/graph/graph_viewport.cpp
        src/ui/reader/article_reader.hpp
        src/ui/reader/article_reader.cpp
        src/ui/sidebar/control_sidebar.hpp
        src/ui/sidebar/control_sidebar.cpp
        src/ui/race/race_panel.hpp
        src/ui/race/race_panel.cpp
        src/ui/settings/app_settings.hpp
        src/ui/settings/app_settings.cpp
        src/ui/settings/settings_dialog.hpp
        src/ui/settings/settings_dialog.cpp
        src/ui/main_window.hpp
        src/ui/main_window.cpp
    )
    target_include_directories(wiki_ui_components PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_ui_components
        PUBLIC
            wiki_theme
            wiki_storage
            wiki_core
            wiki_warnings
            Qt6::Widgets
            Qt6::OpenGL
            Qt6::OpenGLWidgets
            Qt6::Concurrent
            nlohmann_json::nlohmann_json
    )
    if(WIN32)
        target_sources(wiki_ui_components PRIVATE src/ui/graph/touchpad_pan_backend_win.cpp)
        target_link_libraries(wiki_ui_components PRIVATE ole32)
    else()
        target_sources(wiki_ui_components PRIVATE src/ui/graph/touchpad_pan_backend_stub.cpp)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/main.cpp")
        add_executable(wiki_app src/ui/main.cpp)
        if(WIN32)
            target_sources(wiki_app PRIVATE resources/app_icon.rc)
        endif()
        target_link_libraries(wiki_app PRIVATE wiki_ui_components wiki_warnings)
        wiki_deploy_runtime_deps(wiki_app TRUE)
    endif()
elseif(TARGET wiki_storage AND TARGET wiki_theme AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/main.cpp")
    add_executable(wiki_app
        src/ui/graph/spatial_index.hpp
        src/ui/graph/spatial_index.cpp
        src/ui/graph/graph_viewport.hpp
        src/ui/graph/graph_viewport.cpp
        src/ui/main_window.hpp
        src/ui/main_window.cpp
        src/ui/main.cpp
    )
    target_include_directories(wiki_app PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(wiki_app
        PRIVATE
            wiki_theme
            wiki_storage
            wiki_core
            wiki_warnings
            Qt6::Widgets
            Qt6::OpenGL
            Qt6::OpenGLWidgets
            Qt6::Concurrent
            nlohmann_json::nlohmann_json
    )
    wiki_deploy_runtime_deps(wiki_app TRUE)
endif()

# ---------------------------------------------------------------------------
# Automated Tests (Catch2 + CTest)
# ---------------------------------------------------------------------------
if(BUILD_TESTING)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_smoke.cpp")
        add_executable(test_smoke
            tests/test_smoke.cpp
            resources/fonts.qrc
        )
        target_include_directories(test_smoke PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_smoke
            PRIVATE
                wiki_warnings
                Catch2::Catch2WithMain
                Qt6::Core
                sqlite3_static
                nlohmann_json::nlohmann_json
                pugixml
                bz2_static
        )
        if(OpenMP_CXX_FOUND)
            target_link_libraries(test_smoke PRIVATE OpenMP::OpenMP_CXX)
        endif()
        wiki_deploy_runtime_deps(test_smoke FALSE)
        wiki_register_test(test_smoke)
    endif()

    if(TARGET wiki_core AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_csr_and_codec.cpp")
        add_executable(test_csr_and_codec tests/test_csr_and_codec.cpp)
        target_link_libraries(test_csr_and_codec PRIVATE wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_csr_and_codec FALSE)
        wiki_register_test(test_csr_and_codec)
    endif()

    if(TARGET wiki_core AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_structural_classifier.cpp")
        add_executable(test_structural_classifier tests/test_structural_classifier.cpp)
        target_link_libraries(test_structural_classifier PRIVATE wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_structural_classifier FALSE)
        wiki_register_test(test_structural_classifier)
    endif()

    if(TARGET wiki_core AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_graph_algorithms.cpp")
        add_executable(test_graph_algorithms tests/test_graph_algorithms.cpp)
        target_link_libraries(test_graph_algorithms PRIVATE wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_graph_algorithms FALSE)
        wiki_register_test(test_graph_algorithms)
    endif()

    if(TARGET wiki_core AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_title_index.cpp")
        add_executable(test_title_index tests/test_title_index.cpp)
        target_link_libraries(test_title_index PRIVATE wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_title_index FALSE)
        wiki_register_test(test_title_index)
    endif()

    if(TARGET wiki_storage AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_storage.cpp")
        add_executable(test_storage tests/test_storage.cpp)
        target_link_libraries(test_storage PRIVATE wiki_storage wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_storage FALSE)
        wiki_register_test(test_storage)
    endif()

    if(TARGET wiki_theme AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_theme_palette.cpp")
        add_executable(test_theme_palette tests/test_theme_palette.cpp)
        target_link_libraries(test_theme_palette PRIVATE wiki_theme wiki_core wiki_warnings Catch2::Catch2WithMain)
        wiki_deploy_runtime_deps(test_theme_palette TRUE)
        wiki_register_test(test_theme_palette)
    endif()

    if(TARGET wiki_storage AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wikitext_and_etl.cpp")
        add_executable(test_wikitext_and_etl
            tests/test_wikitext_and_etl.cpp
            src/etl/xml_dump_reader.cpp
            src/etl/wikitext_converter.cpp
            src/etl/category_mapper.cpp
        )
        target_include_directories(test_wikitext_and_etl PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(test_wikitext_and_etl
            PRIVATE
                wiki_storage
                wiki_core
                wiki_warnings
                pugixml
                bz2_static
                nlohmann_json::nlohmann_json
                Catch2::Catch2WithMain
        )
        if(OpenMP_CXX_FOUND)
            target_link_libraries(test_wikitext_and_etl PRIVATE OpenMP::OpenMP_CXX)
        endif()
        wiki_deploy_runtime_deps(test_wikitext_and_etl FALSE)
        wiki_register_test(test_wikitext_and_etl)
    endif()

    if(TARGET wiki_ui_components AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ui_models.cpp")
        add_executable(test_ui_models tests/test_ui_models.cpp)
        target_link_libraries(test_ui_models
            PRIVATE
                wiki_ui_components
                wiki_warnings
                Catch2::Catch2WithMain
        )
        wiki_deploy_runtime_deps(test_ui_models TRUE)
        wiki_register_test(test_ui_models)
    endif()
endif()
