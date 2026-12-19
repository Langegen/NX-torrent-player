cmake_minimum_required(VERSION 3.15)

# ---------------------------------------------------------------------------
# NX Torrent Player — borealis (official Horizon-style UI) front-end.
# Modeled on borealis/demo/CMakeLists.txt, Switch target only.
# ---------------------------------------------------------------------------

set(BOREALIS_LIBRARY ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/library)

include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)

option(USE_SHARED_LIB "" OFF)
cmake_dependent_option(USE_SYSTEM_FMT "" OFF "NOT USE_SHARED_LIB" ON)
cmake_dependent_option(USE_SYSTEM_TINYXML2 "" OFF "NOT USE_SHARED_LIB" ON)
cmake_dependent_option(USE_SYSTEM_TWEENY "" OFF "NOT USE_SHARED_LIB" ON)

set(CMAKE_NO_SYSTEM_FROM_IMPORTED ON)

include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

project(NX-torrent-player)
set(VERSION_MAJOR "1")
set(VERSION_MINOR "6")
set(VERSION_ALTER "")
set(PROJECT_AUTHOR "shodowlo")
# On-device app name shown in the Homebrew Menu.
set(APP_TITLE "NX Torrent Player")
set(PROJECT_TITLEID "0x010000000000A123")

# Where the in-app updater looks for a newer release. UPDATE_REPO is the GitHub
# "owner/name"; override UPDATE_API_URL to point the updater somewhere else
# entirely -- a local HTTP server serving a fake release JSON is how the update
# flow gets tested without publishing one:
#   cmake . -DUPDATE_API_URL=http://192.168.1.20:8000/latest.json
# This fork publishes its own releases: pointing at upstream made the updater
# replace the fork with an upstream build (losing Jackett, History, ...).
set(UPDATE_REPO "Langegen/NX-torrent-player" CACHE STRING "GitHub owner/name for updates")
set(UPDATE_API_URL "https://api.github.com/repos/${UPDATE_REPO}/releases/latest"
    CACHE STRING "Release API endpoint the updater polls")
# A tag's release (its changelog), the tag appended. Same repo as above.
set(UPDATE_TAG_URL "https://api.github.com/repos/${UPDATE_REPO}/releases/tags/"
    CACHE STRING "Release-by-tag endpoint, the tag is appended")
# The TMDB key a build ships with (a v3 key or a v4 read token), used when the
# user has not entered one in Options. Defaults to a working built-in key.
set(TMDB_API_KEY "8cf43ad9c085135b9479ad5cf6bbcbda" CACHE STRING "Default TMDB API key / read token")
# Default TMDB proxy base URL (empty = built-in fallback)
set(TMDB_PROXY_URL "https://nx-tmdb-proxy.langegen.workers.dev" CACHE STRING "Default TMDB proxy URL")
# Optional default Google Drive OAuth credentials (TVs and Limited Input devices)
set(GDRIVE_CLIENT_ID "368701728051-fphf1cnob488rv09q5gsjfsjul7ekuid.apps.googleusercontent.com" CACHE STRING "Default Google Drive OAuth Client ID")
set(GDRIVE_CLIENT_SECRET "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" CACHE STRING "Default Google Drive OAuth Client Secret")
set(PROJECT_ICON ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon.jpg)
set(PROJECT_RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/library/borealis/resources)

add_subdirectory(${BOREALIS_LIBRARY} borealis)

find_package(Threads REQUIRED)
list(APPEND APP_PLATFORM_LIB ${CMAKE_THREAD_LIBS_INIT})

find_package(PkgConfig REQUIRED)
if (PLATFORM_SWITCH)
    set(PKG_CONFIG_USE_STATIC_LIBS ON)  # Switch links everything statically
endif ()
pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
# Metahub serves some Stremio posters as WebP, which nanovg's stb_image cannot
# decode; libwebp lets us convert them (see app/stremio.cpp).
pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp)

# UI (app/, C++) + our torrent engine (engine/, C).
file(GLOB_RECURSE MAIN_SRC ${CMAKE_CURRENT_SOURCE_DIR}/app/*.cpp)
set(ENGINE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/engine)
# torrentfs.c is the streaming engine, ported from TorrentShopNX: one poll()
# netloop, a block-level scheduler (several peers per piece, hedged requests,
# endgame), PEX, a persistent DHT service, incoming peers + UPnP, uTP.
# engine_services.c starts the process-wide parts (DHT, listener, log).
set(ENGINE_SRC
    ${ENGINE_DIR}/bencode.c ${ENGINE_DIR}/torrent_meta.c ${ENGINE_DIR}/torrentfs.c
    ${ENGINE_DIR}/bt_peer.c ${ENGINE_DIR}/mse_peer.c ${ENGINE_DIR}/magnet.c
    ${ENGINE_DIR}/udp_tracker.c ${ENGINE_DIR}/dht.c ${ENGINE_DIR}/dhtclient.c
    ${ENGINE_DIR}/listen.c ${ENGINE_DIR}/upnp.c ${ENGINE_DIR}/engine_log.c
    ${ENGINE_DIR}/engine_services.c
    ${ENGINE_DIR}/udpdiag.c ${ENGINE_DIR}/stream.c ${ENGINE_DIR}/httpsrc.c
    ${ENGINE_DIR}/hls_proxy.c ${ENGINE_DIR}/hlssrc.c
    ${ENGINE_DIR}/utp.cpp ${ENGINE_DIR}/utp_utils.cpp ${ENGINE_DIR}/utpbridge.cpp
    ${ENGINE_DIR}/utp_nb.cpp)
# libutp needs -DPOSIX for its socket types (SOCKADDR_STORAGE etc) on Switch.
if (PLATFORM_SWITCH)
    set_source_files_properties(${ENGINE_SRC} PROPERTIES COMPILE_DEFINITIONS "POSIX"
        COMPILE_OPTIONS "-include;${ENGINE_DIR}/engine_compat.h")
endif ()
list(APPEND MAIN_SRC ${ENGINE_SRC})

if (PLATFORM_SWITCH)
    list(APPEND MAIN_SRC ${BOREALIS_LIBRARY}/lib/platforms/switch/switch_wrapper.c)
endif ()

program_target(${PROJECT_NAME} "${MAIN_SRC}")
set_target_properties(${PROJECT_NAME} PROPERTIES CXX_STANDARD 17)

# A printf/snprintf whose arguments don't match its format string is always a
# bug, and on Switch it is a console-crashing one: a shifted %s dereferences an
# int as a pointer and data aborts. These were silently compiling before, so
# make them hard errors rather than warnings nobody reads. Scoped to our target
# so vendored borealis keeps building as-is.
target_compile_options(${PROJECT_NAME} PRIVATE -Wformat -Werror=format)

# One source of truth for the version: it names the release archive, is shown in
# Options, and is what the updater compares against the latest tag.
if (VERSION_ALTER STREQUAL "")
    set(APP_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}")
else ()
    set(APP_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_ALTER}")
endif ()

target_compile_definitions(${PROJECT_NAME} PRIVATE
    HLS_PROXY_ENABLE_AES=1
    APP_VERSION="${APP_VERSION}"
    UPDATE_API_URL="${UPDATE_API_URL}"
    UPDATE_TAG_URL="${UPDATE_TAG_URL}"
    TMDB_API_KEY="${TMDB_API_KEY}"
    TMDB_PROXY_URL="${TMDB_PROXY_URL}"
    GDRIVE_CLIENT_ID="${GDRIVE_CLIENT_ID}"
    GDRIVE_CLIENT_SECRET="${GDRIVE_CLIENT_SECRET}")

if (PLATFORM_SWITCH)
    # Bundle borealis' resources into the nro's romfs (borealis reads them from
    # "romfs:/"). The font is dropped — borealis uses the Switch shared system
    # font on device. This mirrors borealis/demo's Switch packaging.
    add_custom_target(${PROJECT_NAME}.nro DEPENDS ${PROJECT_NAME}
        COMMAND ${NX_NACPTOOL_EXE} --create "${APP_TITLE}" "${PROJECT_AUTHOR}" "${APP_VERSION}" ${PROJECT_NAME}.nacp --titleid=${PROJECT_TITLEID}
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${PROJECT_RESOURCES} ${CMAKE_BINARY_DIR}/resources
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/resources/font
        # Drop borealis' demo/sample resources -- our app ships its own UI in code
        # and its own assets, so none of these are read on device (~1.7 MB, mostly
        # the pokemon demo images). Kept: img/sys (header battery/wifi), material
        # (icon font), and ALL of i18n -- borealis' button hints (OK/Back/Exit)
        # live in those json files, so pruning them blanked the hint labels.
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/resources/img/pokemon
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/resources/xml
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/resources/icon
        COMMAND ${CMAKE_COMMAND} -E remove -f
            ${CMAKE_BINARY_DIR}/resources/img/tiles.png
            ${CMAKE_BINARY_DIR}/resources/img/demo_icon.jpg
            ${CMAKE_BINARY_DIR}/resources/img/borealis_256.png
            ${CMAKE_BINARY_DIR}/resources/img/borealis_96.png
        # Bundle our loading-screen logo, list icon and the Stremio mark at romfs:/.
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/NX-torrent-player-bg-rounded.png ${CMAKE_BINARY_DIR}/resources/NX-torrent-player-bg-rounded.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/video-icon.png ${CMAKE_BINARY_DIR}/resources/video-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/magnet-icon.png ${CMAKE_BINARY_DIR}/resources/magnet-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/stremio-icon.png ${CMAKE_BINARY_DIR}/resources/stremio-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/local-tab-icon.png ${CMAKE_BINARY_DIR}/resources/local-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/SpaceGrotesk-Medium.ttf ${CMAKE_BINARY_DIR}/resources/SpaceGrotesk-Medium.ttf
        # The CA store curl checks certificates against (Mozilla's roots, from
        # curl.se/ca). The console mounts none, so it has to ride in the romfs --
        # refresh it from there when roots rotate. See app/http.cpp.
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/cacert.pem ${CMAKE_BINARY_DIR}/resources/cacert.pem
        # Test patterns for the picture calibration screen (tools/make_patterns.py).
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/assets/patterns ${CMAKE_BINARY_DIR}/resources/patterns
        COMMAND ${NX_ELF2NRO_EXE} ${PROJECT_NAME}.elf ${PROJECT_NAME}.nro --icon=${PROJECT_ICON} --nacp=${PROJECT_NAME}.nacp --romfsdir=${CMAKE_BINARY_DIR}/resources
    )

endif ()

if (NOT PLATFORM_SWITCH)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${PROJECT_RESOURCES} ${CMAKE_BINARY_DIR}/resources
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/NX-torrent-player-bg-rounded.png ${CMAKE_BINARY_DIR}/resources/NX-torrent-player-bg-rounded.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/video-icon.png ${CMAKE_BINARY_DIR}/resources/video-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/magnet-icon.png ${CMAKE_BINARY_DIR}/resources/magnet-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/stremio-icon.png ${CMAKE_BINARY_DIR}/resources/stremio-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/local-tab-icon.png ${CMAKE_BINARY_DIR}/resources/local-icon.png
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/SpaceGrotesk-Medium.ttf ${CMAKE_BINARY_DIR}/resources/SpaceGrotesk-Medium.ttf
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/assets/cacert.pem ${CMAKE_BINARY_DIR}/resources/cacert.pem
        # Test patterns for the picture calibration screen (tools/make_patterns.py).
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/assets/patterns ${CMAKE_BINARY_DIR}/resources/patterns
    )
    if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/pc_deps/mpv/libmpv-2.dll")
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/pc_deps/mpv/libmpv-2.dll ${CMAKE_BINARY_DIR}/libmpv-2.dll
        )
    endif ()
endif ()

if (NOT PLATFORM_SWITCH)
    target_include_directories(${PROJECT_NAME} BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/compat)
endif ()

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/app
    ${CMAKE_CURRENT_SOURCE_DIR}/engine
    ${CMAKE_CURRENT_SOURCE_DIR}/include  # libutp
    ${BOREALIS_LIBRARY}/include/borealis/extern       # glad/glad.h
    ${BOREALIS_LIBRARY}/lib/extern/glfw/include        # GLFW/glfw3.h
    ${BOREALIS_LIBRARY}/lib/extern/glfw/deps)          # stb_image_write.h
target_compile_options(${PROJECT_NAME} PRIVATE -ffunction-sections -fdata-sections ${APP_PLATFORM_OPTION})
# Drop unreferenced functions/data (paired with -ffunction/-fdata-sections above)
# so the linker only keeps the mpv/ffmpeg code actually reached, shrinking the nro.
target_link_options(${PROJECT_NAME} PRIVATE -Wl,--gc-sections)
target_link_libraries(${PROJECT_NAME} PRIVATE
    borealis
    PkgConfig::MPV
    PkgConfig::CURL
    PkgConfig::WEBP
    mbedtls mbedx509 mbedcrypto z
    ${APP_PLATFORM_LIB})
