cmake_minimum_required(VERSION 3.21)

# =============================================================================
#  Immage Accelerator - source of truth for local photo-library metadata (morfSystem).
# =============================================================================

# Version is controlled by the VERSION file (morfSystem convention).
set(MORFPHOTO_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MORFPHOTO_VERSION_FILE}")
file(STRINGS "${MORFPHOTO_VERSION_FILE}" MORFPHOTO_VERSION_FROM_FILE LIMIT_COUNT 1)
string(STRIP "${MORFPHOTO_VERSION_FROM_FILE}" MORFPHOTO_VERSION_FROM_FILE)

project(morfPhoto VERSION "${MORFPHOTO_VERSION_FROM_FILE}" LANGUAGES CXX)

# --- Standard C++ ---------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# --- Release LTO/IPO optimization (when supported by the compiler) --------
option(MORFPHOTO_ENABLE_IPO "Enable interprocedural optimization (LTO/IPO) in Release builds" ON)
if(MORFPHOTO_ENABLE_IPO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT MORFPHOTO_IPO_SUPPORTED OUTPUT MORFPHOTO_IPO_ERROR LANGUAGES CXX)
    if(MORFPHOTO_IPO_SUPPORTED)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    else()
        message(STATUS "Immage Accelerator: IPO/LTO unavailable (${MORFPHOTO_IPO_ERROR})")
    endif()
endif()

# --- Qt: automatic moc generation (QObject classes) -----------------------
set(CMAKE_AUTOMOC ON)

# Core + Network: inbound HTTP server, outbound HTTP client, JSON.
# Sql: local SQLite database for photo metadata.
# Concurrent: each indexing pass runs on a pool thread.
find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Sql Concurrent)
find_package(ZLIB QUIET)

# --- Build recording (best effort) ----------------------------------------
# Measures actual compiler work and reports its duration to morfAnalytics
# (POST /api/monitor/activity), regardless of how the build was started:
# direct `cmake --build`, `morf upgrade`, or morfDeploy (a marker prevents
# double counting by morfDeploy). If no URL is configured, this is a silent
# no-op. Call before declaring targets.
include("${CMAKE_CURRENT_SOURCE_DIR}/third_party/morf/morfdeploy/record_compile.cmake")
morf_enable_compile_recording()

# --- morfBeacon dependency (LAN presence announcement) --------------------
# morfBeacon is VENDORED under third_party/morf/beacon and statically linked,
# so the project builds without an external checkout on Windows, Linux x64, and
# Raspberry Pi (ARM64). Do not edit third_party/; sync it with
# scripts/sync-morf.(sh|ps1).
if(NOT TARGET morfBeacon::morfBeacon)
    add_subdirectory(third_party/morf/beacon)
endif()

# --- Library ---------------------------------------------------------------
add_library(morfPhoto STATIC
    src/ModuleRegistry.cpp
    src/HttpServer.cpp
    src/Service.cpp
    src/Paths.cpp                         # resolve locations (FILESYSTEM.md convention)
    src/ModuleFactory.cpp
    # --- Photo domain (Immage Accelerator) ---
    src/PhotoRepository.cpp               # SQLite repository: source of truth for metadata
    src/ExifExtractor.cpp                 # ExifTool extraction (QProcess -stay_open)
    src/PhotoScanner.cpp                  # filesystem traversal + scope guard
    src/ContextFile.cpp                   # read/write .morfphoto.json (per-directory context)
    src/LibraryMetadata.cpp               # combine EXIF + XMP (sidecars, versions, labels)
    src/Indexer.cpp                       # reconciliation pass (classification, single-pass guard)
    src/FolderWatcher.cpp                 # inotify watcher (near-real-time updates)
    src/PhotoModule.cpp                   # domain module: assembles the photo service
    src/EditedThumbnails.cpp              # thumbnails of edited photos, uploaded by Immage
    src/SourceManager.cpp                 # pushed SMB sources (mounted by privileged helper)
    src/PhotoApi.cpp                      # /api/v1 routing (delegated by HttpServer)
    src/FaceDetect.cpp                    # YuNet/SFace/ArcFace pure math, alignment, crops, CLIP share
    src/FaceOrt.cpp                       # dynamic ONNX Runtime C API wrapper (low-RAM NAS options)
    src/FaceStore.cpp                     # isolated SQLite WAL store + monotonic seq delta feed
    src/FaceService.cpp                   # low-priority background face worker + on-demand API
    include/morfphoto/PhotoTypes.h
    include/morfphoto/PhotoSchema.h
    include/morfphoto/PhotoRepository.h
    include/morfphoto/ExifExtractor.h
    include/morfphoto/PhotoScanner.h
    include/morfphoto/LibraryMetadata.h
    include/morfphoto/ContextFile.h
    include/morfphoto/Indexer.h
    include/morfphoto/FolderWatcher.h
    include/morfphoto/PhotoModule.h
    include/morfphoto/EditedThumbnails.h
    include/morfphoto/SourceManager.h
    include/morfphoto/PhotoApi.h
    include/morfphoto/FaceDetect.h
    include/morfphoto/FaceOrt.h
    include/morfphoto/FaceStore.h
    include/morfphoto/FaceService.h
    include/morfphoto/IModule.h
    include/morfphoto/ModuleRegistry.h
    include/morfphoto/ServiceConfig.h
    include/morfphoto/ModuleFactory.h
    include/morfphoto/HttpServer.h
    include/morfphoto/Service.h
    include/morfphoto/Version.h
)
add_library(morfPhoto::morfPhoto ALIAS morfPhoto)

target_include_directories(morfPhoto PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

set(MORFPHOTO_ONNXRUNTIME_INCLUDE_DIR "" CACHE PATH "Optional external directory containing onnxruntime_c_api.h")
if(MORFPHOTO_ONNXRUNTIME_INCLUDE_DIR)
    target_include_directories(morfPhoto PRIVATE "${MORFPHOTO_ONNXRUNTIME_INCLUDE_DIR}")
else()
    target_include_directories(morfPhoto PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/onnxruntime")
endif()

target_link_libraries(morfPhoto
    PUBLIC  Qt6::Core Qt6::Network Qt6::Sql Qt6::Concurrent
    PRIVATE Qt6::Gui morfBeacon::morfBeacon)

if(ZLIB_FOUND)
    target_link_libraries(morfPhoto PRIVATE ZLIB::ZLIB)
    target_compile_definitions(morfPhoto PRIVATE MORFPHOTO_HAS_ZLIB=1)
endif()

# Version number available to the code.
target_compile_definitions(morfPhoto PUBLIC MORFPHOTO_VERSION="${PROJECT_VERSION}")

if(MSVC)
    target_compile_options(morfPhoto PRIVATE /utf-8)
endif()

# --- Service target (standalone daemon) ----------------------------------
add_subdirectory(service)

# Report build duration to morfAnalytics after linking the service binary.
morf_record_target_build(morfphoto "morfPhoto")

# --- Privileged helper (Linux only) ---------------------------------------
# Only root entry point: mounts an SMB share read-only. Built beside the service
# binary and installed setuid by morfDeploy (see agent/).
if(UNIX AND NOT APPLE)
    add_subdirectory(agent)
endif()

# --- Headless smoke test (no network or ExifTool required) -----------------
#   cmake --preset mingw -DMORFPHOTO_BUILD_SMOKE=ON && ctest --preset mingw
# Checks the domain (scanner, EXIF mapping, indexing cycle) against the library
# without external dependencies.
option(MORFPHOTO_BUILD_SMOKE "Build the photo-domain smoke test" OFF)
if(MORFPHOTO_BUILD_SMOKE)
    enable_testing()
    add_executable(morfphoto_smoke test/smoke_main.cpp)
    target_link_libraries(morfphoto_smoke PRIVATE morfPhoto::morfPhoto Qt6::Gui morfBeacon::morfBeacon)
    add_test(NAME smoke COMMAND morfphoto_smoke)

    add_executable(morfphoto_faces_test test/test_faces.cpp)
    target_link_libraries(morfphoto_faces_test PRIVATE morfPhoto::morfPhoto Qt6::Gui)
    add_test(NAME faces COMMAND morfphoto_faces_test)

    add_executable(morfphoto_edited_test test/test_edited_thumbnails.cpp)
    target_link_libraries(morfphoto_edited_test PRIVATE morfPhoto::morfPhoto morfBeacon::morfBeacon Qt6::Gui Qt6::Network Qt6::Concurrent)
    add_test(NAME edited-thumbnails COMMAND morfphoto_edited_test)
endif()
