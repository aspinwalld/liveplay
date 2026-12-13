cmake_minimum_required(VERSION 3.21)

# vcpkg manifest mode: pick up the toolchain automatically when present.
# Set VCPKG_ROOT in your environment (CI does this for you).
if(DEFINED ENV{VCPKG_ROOT} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "Vcpkg toolchain file")
endif()

# macOS floor: 13.3, the first release whose libc++ dylib has the floating-point
# std::to_chars that std::format needs. Must be set before project(). The
# overlay triplets in triplets/ build the vcpkg dependencies to the same floor,
# so no static library drags in a newer OS's libc++ symbols (issue #81).
if(CMAKE_HOST_APPLE)  # APPLE is not defined until project()
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS version")
    set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/triplets" CACHE STRING "")
endif()

# Read version from vcpkg.json to keep build version in sync with package manifest
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json" VCPKG_JSON_CONTENT)
string(JSON LIVEPLAY_VERSION GET "${VCPKG_JSON_CONTENT}" "version-string")

project(liveplay-server
    VERSION ${LIVEPLAY_VERSION}
    DESCRIPTION "LivePlay headless audio engine and control server"
    LANGUAGES C CXX
)

# The --silent tray icon is AppKit on macOS (see src/tray/tray_mac.mm).
if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for clangd / IDE integration.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Compile options
# ---------------------------------------------------------------------------
if(MSVC)
    # /bigobj — Crow's heavy template instantiation pushes control_server.cpp
    # past the default COFF section limit.
    add_compile_options(/W4 /permissive- /Zc:__cplusplus /utf-8 /bigobj)
    add_compile_definitions(
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00   # Target Windows 10+
    )
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()

# ---------------------------------------------------------------------------
# macOS: libc++ availability
# ---------------------------------------------------------------------------
# Never define _LIBCPP_DISABLE_AVAILABILITY. libc++ uses the availability
# annotations both to reject calls the deployment target's dylib lacks AND to
# pick inline fallbacks for them. With the annotations off, the macOS 26 SDK
# emitted calls to std::__hash_memory, which older dylibs don't export, and the
# server segfaulted before main() on every macOS below 26 (issue #81). The 13.3
# floor above is what lets std::format compile with the annotations on.

# ---------------------------------------------------------------------------
# Dependencies (resolved via vcpkg manifest — see vcpkg.json)
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Crow CONFIG REQUIRED)
# TagLib's exported targets reference ZLIB::ZLIB in their link interface.
# We must resolve it here so the target exists when TagLib is consumed —
# otherwise CMake errors out on macOS / Linux with:
#   "the link interface of target 'taglib::tag' contains: ZLIB::ZLIB but
#    the target was not found."
find_package(ZLIB REQUIRED)
find_package(unofficial-taglib CONFIG QUIET)
if(NOT unofficial-taglib_FOUND)
    find_package(TagLib CONFIG REQUIRED)
endif()
# vcpkg's miniaudio is header-only; the implementation TU is compiled below.
find_path(MINIAUDIO_INCLUDE_DIR miniaudio.h REQUIRED)
# miniz — used for .lpa (zip) packaging of project exports/imports.
find_package(miniz CONFIG REQUIRED)
# Event system (#84): MIDI out and the HTTP client. OSC needs only asio, which
# arrives with Crow.
find_package(RtMidi CONFIG REQUIRED)
find_package(httplib CONFIG REQUIRED)
# libsodium — password hashing (Argon2id) and token signing for the user store.
# Nothing here rolls its own crypto: the point of the dependency is that the
# primitives, the constant-time comparisons and the CSPRNG all come from one
# audited library rather than from us.
#
# vcpkg has exported this under two different names across versions, so probe
# for both — same pattern as TagLib below.
find_package(unofficial-sodium CONFIG QUIET)
if(NOT unofficial-sodium_FOUND)
    find_package(sodium CONFIG REQUIRED)
endif()

# ---------------------------------------------------------------------------
# miniaudio implementation translation unit
# Header-only libs need exactly one TU that defines MINIAUDIO_IMPLEMENTATION.
# ---------------------------------------------------------------------------
add_library(liveplay_miniaudio STATIC src/audio/miniaudio_impl.c)
target_include_directories(liveplay_miniaudio PUBLIC ${MINIAUDIO_INCLUDE_DIR})
# Suppress narrowing warnings inside the miniaudio header (third-party, not our code).
if(MSVC)
    target_compile_options(liveplay_miniaudio PRIVATE /wd4244)
endif()

if(APPLE)
    target_link_libraries(liveplay_miniaudio
        PUBLIC
            "-framework CoreAudio"
            "-framework AudioToolbox"
            "-framework AudioUnit"
            "-framework CoreFoundation"
    )
elseif(UNIX)
    find_package(ALSA)
    if(ALSA_FOUND)
        target_link_libraries(liveplay_miniaudio PUBLIC ALSA::ALSA)
    endif()
    target_link_libraries(liveplay_miniaudio PUBLIC ${CMAKE_DL_LIBS} Threads::Threads m)
elseif(WIN32)
    target_link_libraries(liveplay_miniaudio PUBLIC ole32 winmm)
endif()

# ---------------------------------------------------------------------------
# OSC core library: packets and bundles, stream framing, address patterns.
# Standard library only, so the event plugins, the OSC control interface and
# the tests share one implementation (docs/osc/OSC_DEV_GUIDE.md, WP1).
# ---------------------------------------------------------------------------
add_library(liveplay-osc-core STATIC
    src/osc/codec.cpp
    src/osc/framing.cpp
    src/osc/pattern.cpp
)
target_include_directories(liveplay-osc-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---------------------------------------------------------------------------
# The OSC control interface, a service plugin (docs/osc/, OSC WP5 onward).
# It reaches LivePlay only through the ApiClient interface: it links the OSC
# core, nlohmann/json and asio, and includes nothing from liveplay/core,
# liveplay/audio, liveplay/net or Crow (check-osc-map.mjs checks). Logger
# comes from the executable it is linked into.
# ---------------------------------------------------------------------------
#
# docs-site/public/api/osc.json, the address map, is compiled in (OSC WP6):
# what a client may send, the handler that answers it and the routes it
# stands for come from one file, which check-osc-map.mjs holds to the API
# catalog. Written only when it changes, so a configure doesn't rebuild it.
set(LIVEPLAY_OSC_MAP "${CMAKE_CURRENT_SOURCE_DIR}/../docs-site/public/api/osc.json")
file(READ "${LIVEPLAY_OSC_MAP}" _osc_map_hex HEX)
file(SIZE "${LIVEPLAY_OSC_MAP}" LIVEPLAY_OSC_MAP_SIZE)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _osc_map_bytes "${_osc_map_hex}")
string(REPEAT "0x[0-9a-f][0-9a-f]," 24 _osc_map_row)
string(REGEX REPLACE "(${_osc_map_row})" "\\1\n" LIVEPLAY_OSC_MAP_BYTES "${_osc_map_bytes}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/osc_map_data.cpp" @ONLY CONTENT
"// Generated by server/CMakeLists.txt from docs-site/public/api/osc.json. Do not edit.
#include <cstddef>
namespace liveplay::plugins::osc {
extern const unsigned char kOscMapJson[];
extern const std::size_t kOscMapJsonSize;
const unsigned char kOscMapJson[] = {
@LIVEPLAY_OSC_MAP_BYTES@};
const std::size_t kOscMapJsonSize = @LIVEPLAY_OSC_MAP_SIZE@;
} // namespace liveplay::plugins::osc
")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LIVEPLAY_OSC_MAP}")

add_library(liveplay-osc-plugin STATIC
    src/plugins/osc/address_map.cpp
    src/plugins/osc/args.cpp
    src/plugins/osc/clients.cpp
    src/plugins/osc/dispatch.cpp
    src/plugins/osc/handlers.cpp
    src/plugins/osc/handlers_bus.cpp
    src/plugins/osc/handlers_cart.cpp
    src/plugins/osc/handlers_cue.cpp
    src/plugins/osc/handlers_later.cpp
    src/plugins/osc/handlers_master.cpp
    src/plugins/osc/handlers_project.cpp
    src/plugins/osc/handlers_query.cpp
    src/plugins/osc/handlers_transport.cpp
    src/plugins/osc/lanes.cpp
    src/plugins/osc/net.cpp
    src/plugins/osc/plugin.cpp
    src/plugins/osc/replies.cpp
    src/plugins/osc/settings.cpp
    src/plugins/osc/shared.cpp
    src/plugins/osc/space.cpp
    src/plugins/osc/state.cpp
    src/plugins/osc/subs.cpp
    src/plugins/osc/tunnel.cpp
    src/plugins/osc/values.cpp
    src/plugins/osc/watch.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/generated/osc_map_data.cpp"
)
target_include_directories(liveplay-osc-plugin PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(liveplay-osc-plugin
    PUBLIC liveplay-osc-core nlohmann_json::nlohmann_json asio::asio Threads::Threads
)
# As Crow builds asio for the rest of the server, so both agree on it.
target_compile_definitions(liveplay-osc-plugin PUBLIC ASIO_NO_DEPRECATED)
if(WIN32)
    target_link_libraries(liveplay-osc-plugin PUBLIC ws2_32 mswsock)
endif()

# ---------------------------------------------------------------------------
# Server executable
# ---------------------------------------------------------------------------
if(WIN32)
    # Embed the app icon and version info from the Windows resource script.
    # The .rc file uses a path relative to its own location, so set the
    # RC_FLAGS include directory to assets/ so the compiler finds app.ico.
    set(LIVEPLAY_RC "${CMAKE_CURRENT_SOURCE_DIR}/assets/server.rc")
    set(CMAKE_RC_FLAGS "/I\"${CMAKE_CURRENT_SOURCE_DIR}/assets\"")
else()
    set(LIVEPLAY_RC "")
endif()

# --silent's tray icon: one native implementation per platform (tray.hpp).
if(WIN32)
    set(LIVEPLAY_TRAY_SRC src/tray/tray_win.cpp)
elseif(APPLE)
    set(LIVEPLAY_TRAY_SRC src/tray/tray_mac.mm)
    set_source_files_properties(src/tray/tray_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
else()
    set(LIVEPLAY_TRAY_SRC src/tray/tray_linux.cpp)
    # The indicator wants an icon FILE, and the server ships as a single binary,
    # so the PNG is compiled in and written out at run time.
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/assets/tray-icon.png" _tray_icon_hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _tray_icon_bytes "${_tray_icon_hex}")
    set(LIVEPLAY_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    file(WRITE "${LIVEPLAY_GENERATED_DIR}/tray_icon_png.hpp"
        "// Generated by CMakeLists.txt from assets/tray-icon.png. Do not edit.\n"
        "#pragma once\n"
        "inline constexpr unsigned char kTrayIconPng[] = {${_tray_icon_bytes}};\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/tray-icon.png")
endif()

add_executable(liveplay-server
    src/main.cpp
    src/logger.cpp
    src/crash_handler.cpp
    ${LIVEPLAY_TRAY_SRC}
    ${LIVEPLAY_RC}

    # Milestone 2 — audio engine
    src/audio/meter.cpp
    src/audio/limiter.cpp
    src/audio/ltc_generator.cpp
    src/audio/mixer_channel.cpp
    src/audio/playback_item.cpp
    src/audio/engine.cpp

    # Milestone 3 — project state + control plane
    src/core/project_state.cpp
    src/core/output_map.cpp
    src/core/user_store.cpp
    src/core/secrets.cpp
    src/core/user_prefs.cpp
    src/core/server_config.cpp
    src/core/backup_manager.cpp
    src/net/control_server.cpp
    src/net/discovery.cpp

    # Milestone 4 — metadata + waveform
    src/meta/metadata.cpp
    src/meta/waveform.cpp

    # Event system (#84). A new plugin is one file in src/events/plugins/
    # plus a line in builtin_plugins.cpp; see docs/EVENT_PLUGINS.md.
    src/events/dispatcher.cpp
    src/events/builtin_plugins.cpp
    src/events/helpers.cpp
    src/events/plugins/osc.cpp
    src/events/plugins/midi.cpp
    src/events/plugins/http.cpp
    src/events/plugins/liveplay.cpp
    src/events/plugins/xair.cpp

    # Service plugins: long-running parts of the server that see LivePlay
    # only through the API (liveplay/plugins/service.hpp), and that API:
    # loopback REST, socketless commands and a virtual session.
    src/plugins/registry.cpp
    src/net/api_client_local.cpp
)

target_include_directories(liveplay-server
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# A service plugin with a worker thread, which a test can also drive through
# its ApiClient from outside, for the suites that check the service-plugin
# framework (server/tests/e2e/service-plugins-e2e.js, osc-apiclient-e2e.js).
# Never on in a release build.
option(LIVEPLAY_TEST_SERVICE_PLUGIN "Build in the 'test' service plugin" OFF)
if(LIVEPLAY_TEST_SERVICE_PLUGIN)
    target_sources(liveplay-server PRIVATE src/plugins/test_service.cpp)
    target_compile_definitions(liveplay-server PRIVATE LIVEPLAY_TEST_SERVICE_PLUGIN=1)
endif()

target_link_libraries(liveplay-server
    PRIVATE
        Threads::Threads
        nlohmann_json::nlohmann_json
        Crow::Crow
        liveplay_miniaudio
        liveplay-osc-core
        liveplay-osc-plugin
        miniz::miniz
        RtMidi::rtmidi
        httplib::httplib
)

# Link libsodium under whichever target name vcpkg exposed.
if(TARGET unofficial-sodium::sodium)
    target_link_libraries(liveplay-server PRIVATE unofficial-sodium::sodium)
elseif(TARGET sodium)
    target_link_libraries(liveplay-server PRIVATE sodium)
endif()

# Link TagLib under whichever target name vcpkg exposed.
if(TARGET TagLib::tag)
    target_link_libraries(liveplay-server PRIVATE TagLib::tag)
elseif(TARGET TagLib::TagLib)
    target_link_libraries(liveplay-server PRIVATE TagLib::TagLib)
elseif(TARGET unofficial::taglib::tag)
    target_link_libraries(liveplay-server PRIVATE unofficial::taglib::tag)
endif()

if(APPLE)
    target_link_libraries(liveplay-server PRIVATE "-framework Cocoa")
elseif(UNIX)
    # tray_linux.cpp dlopens the indicator library; nothing else is linked.
    target_include_directories(liveplay-server PRIVATE ${LIVEPLAY_GENERATED_DIR})
    target_link_libraries(liveplay-server PRIVATE ${CMAKE_DL_LIBS})
    # The release build uses a newer GCC than the distro it is built on, and
    # its libstdc++ is newer than most users' systems have. Linking the C++
    # runtime in leaves glibc as the only system library the binary asks a
    # version of (issue #71).
    target_link_options(liveplay-server PRIVATE -static-libstdc++ -static-libgcc)
endif()

if(WIN32)
    target_link_libraries(liveplay-server PRIVATE ws2_32 mswsock dbghelp mpr user32 shell32)
    # Modern Windows console: opt in to UTF-8 + VT for the banner.
    target_compile_definitions(liveplay-server PRIVATE UNICODE _UNICODE)
endif()

# Bake version + build identity into the binary.
target_compile_definitions(liveplay-server PRIVATE
    LIVEPLAY_SERVER_VERSION="${PROJECT_VERSION}"
    LIVEPLAY_SERVER_NAME="${PROJECT_NAME}"
)

# ---------------------------------------------------------------------------
# Tests (opt-in; framework-free assertion binaries)
# ---------------------------------------------------------------------------
option(LIVEPLAY_BUILD_TESTS "Build the liveplay test binaries" OFF)
if(LIVEPLAY_BUILD_TESTS)
    enable_testing()
    add_executable(liveplay-meter-tests
        tests/meter_test.cpp
        src/audio/meter.cpp
    )
    target_include_directories(liveplay-meter-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME meter COMMAND liveplay-meter-tests)

    # Device-name normalisation: a renumbered Windows endpoint is the same
    # device, a different channel pair is not.
    add_executable(liveplay-device-name-tests tests/device_name_test.cpp)
    target_include_directories(liveplay-device-name-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME device_name COMMAND liveplay-device-name-tests)

    # Media import naming: a file must never overwrite another cue's (#92).
    add_executable(liveplay-media-names-tests tests/media_names_test.cpp)
    target_include_directories(liveplay-media-names-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME media_names COMMAND liveplay-media-names-tests)

    # Playlist tabs and cart pages: running order, addressing, clean-up (#74).
    add_executable(liveplay-show-tabs-tests tests/show_tabs_test.cpp)
    target_include_directories(liveplay-show-tabs-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-show-tabs-tests PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME show_tabs COMMAND liveplay-show-tabs-tests)

    # Credentials in HTTP headers: never shown, never lost (F-01, F-23).
    add_executable(liveplay-secret-headers-tests tests/secret_headers_test.cpp)
    target_include_directories(liveplay-secret-headers-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-secret-headers-tests PRIVATE nlohmann_json::nlohmann_json)
    add_test(NAME secret_headers COMMAND liveplay-secret-headers-tests)

    # Sealing for disk: bound to where a value goes, v1 still opened, nothing
    # sealed without a key, the key file this account's only (R2-02/03/20).
    add_executable(liveplay-secrets-tests
        tests/secrets_test.cpp
        src/core/secrets.cpp
        src/logger.cpp
    )
    target_include_directories(liveplay-secrets-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    if(TARGET unofficial-sodium::sodium)
        target_link_libraries(liveplay-secrets-tests PRIVATE unofficial-sodium::sodium Threads::Threads)
    elseif(TARGET sodium)
        target_link_libraries(liveplay-secrets-tests PRIVATE sodium Threads::Threads)
    endif()
    add_test(NAME secrets COMMAND liveplay-secrets-tests)

    # Mixer strip gain / fade envelope (peek vs. advance).
    # Also covers the PFL monitor taps, which is why limiter.cpp is here: it
    # carries db_to_linear_precise, and the tap gain has to be the same number
    # the engine uses, not a re-derivation of it.
    add_executable(liveplay-mixer-tests
        tests/mixer_channel_test.cpp
        src/audio/mixer_channel.cpp
        src/audio/meter.cpp
        src/audio/limiter.cpp
    )
    target_include_directories(liveplay-mixer-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME mixer COMMAND liveplay-mixer-tests)

    # Filter sections behind the HPF, the LPF and every EQ band. Header-only,
    # so the test needs nothing linked with it.
    add_executable(liveplay-biquad-tests
        tests/biquad_test.cpp
    )
    target_include_directories(liveplay-biquad-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME biquad COMMAND liveplay-biquad-tests)

    # Expander / gate and compressor / limiter. Header-only too.
    add_executable(liveplay-dynamics-tests
        tests/dynamics_test.cpp
    )
    target_include_directories(liveplay-dynamics-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME dynamics COMMAND liveplay-dynamics-tests)

    # Stereo image: the M/S width matrix, bass-mono, the balance law and the
    # correlation meter. Header-only.
    add_executable(liveplay-stereo-tests
        tests/stereo_width_test.cpp
    )
    target_include_directories(liveplay-stereo-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME stereo COMMAND liveplay-stereo-tests)

    # Clock-drift compensation: the resampler and its control loop. Header-only,
    # and the controller is driven by a simulated device rather than by audio —
    # a drift bug that takes twenty minutes to hear runs here in milliseconds.
    add_executable(liveplay-drift-tests
        tests/drift_test.cpp
    )
    target_include_directories(liveplay-drift-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME drift COMMAND liveplay-drift-tests)

    # Bus→bus processing order: Kahn's sort over strip→strip edges, cycle
    # edges dropped deterministically, Monitor excluded. The sort itself is a
    # header-only free function (compute_strip_order in engine.hpp) precisely
    # so it runs here without an audio device — but engine.hpp includes
    # miniaudio's header for the device types, hence the include-path link.
    add_executable(liveplay-topo-tests
        tests/topo_order_test.cpp
    )
    target_include_directories(liveplay-topo-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-topo-tests
        PRIVATE liveplay_miniaudio Threads::Threads
    )
    add_test(NAME topo COMMAND liveplay-topo-tests)

    # Volume automation envelope (2.6): linear-in-dB keyframes on source-file
    # time. Header-only.
    add_executable(liveplay-envelope-tests
        tests/gain_envelope_test.cpp
    )
    target_include_directories(liveplay-envelope-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    add_test(NAME envelope COMMAND liveplay-envelope-tests)

    # Waveform downsampler (single-pass decode, per-channel traces).
    add_executable(liveplay-waveform-tests
        tests/waveform_test.cpp
        src/meta/waveform.cpp
        src/logger.cpp
    )
    target_include_directories(liveplay-waveform-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-waveform-tests
        PRIVATE liveplay_miniaudio Threads::Threads
    )
    add_test(NAME waveform COMMAND liveplay-waveform-tests)

    # OSC core library (OSC WP1): the codec against the OSC 1.0 spec's own
    # examples and a malformed corpus, stream framing split at every byte,
    # pattern matching against a brute-force reference, and 100 000 mutated
    # packets that must decode or be refused without reading past the buffer.
    foreach(_osc_test codec framing pattern mutation)
        add_executable(liveplay-osc-${_osc_test}-tests tests/osc_${_osc_test}_test.cpp)
        target_link_libraries(liveplay-osc-${_osc_test}-tests PRIVATE liveplay-osc-core)
        add_test(NAME osc_${_osc_test} COMMAND liveplay-osc-${_osc_test}-tests)
    endforeach()

    # Service-plugin registry (OSC WP2): start order and reverse stop order,
    # a plugin that throws anywhere is logged and disabled while the others
    # run on, and no two calls into one plugin ever overlap. Runs the test
    # plugin too, so its thread is seen joined.
    add_executable(liveplay-service-registry-tests
        tests/service_registry_test.cpp
        src/plugins/registry.cpp
        src/plugins/test_service.cpp
        src/logger.cpp
    )
    target_include_directories(liveplay-service-registry-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-service-registry-tests
        PRIVATE liveplay-osc-plugin nlohmann_json::nlohmann_json Threads::Threads
    )
    add_test(NAME service_registry COMMAND liveplay-service-registry-tests)

    # The OSC plugin's network layer (OSC WP5), without sockets: who the
    # allow-list admits and with which role, the client cap, the lease run on
    # a clock the test drives, the error budget; and the lanes that run each
    # client's messages in order while different clients run in parallel.
    #
    # And the address map (OSC WP6): the embedded osc.json, its lookups and
    # patterns, the handlers it names against those built, the tunnel's
    # deny-list against control_server.cpp's own rules (read from the source),
    # and what each command sends, through a fake API; and the argument rules.
    #
    # And the state model (OSC WP7): the values every leaf shares (numbers,
    # lengths, time text, dB and faders), the frames it takes and what they
    # change, the derived current and next against summaries, and each leaf
    # and query read and written through a fake API.
    #
    # And the subscriptions (OSC WP8): who a pattern reaches, snapshots,
    # each change sent once, rates, budgets, bundles, T/F, events, merged
    # destinations, run on a clock the test drives; and the watcher's passes
    # through a fake API.
    foreach(_osc_test clients lanes address coerce state subs)
        add_executable(liveplay-osc-${_osc_test}-tests tests/osc_${_osc_test}_test.cpp src/logger.cpp)
        target_include_directories(liveplay-osc-${_osc_test}-tests
            PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src/plugins/osc
        )
        target_link_libraries(liveplay-osc-${_osc_test}-tests PRIVATE liveplay-osc-plugin)
        add_test(NAME osc_${_osc_test} COMMAND liveplay-osc-${_osc_test}-tests)
    endforeach()
    target_compile_definitions(liveplay-osc-address-tests
        PRIVATE LIVEPLAY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )

    # The service principal (OSC WP3): an API token that answers like any
    # other and exists only in memory: never in users.json, an export or the
    # token list, never revocable, untouched by an import.
    add_executable(liveplay-service-principal-tests
        tests/service_principal_test.cpp
        src/core/user_store.cpp
        src/logger.cpp
    )
    target_include_directories(liveplay-service-principal-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-service-principal-tests
        PRIVATE nlohmann_json::nlohmann_json Threads::Threads
    )
    if(TARGET unofficial-sodium::sodium)
        target_link_libraries(liveplay-service-principal-tests PRIVATE unofficial-sodium::sodium)
    elseif(TARGET sodium)
        target_link_libraries(liveplay-service-principal-tests PRIVATE sodium)
    endif()
    add_test(NAME service_principal COMMAND liveplay-service-principal-tests)

    # liveplay.json's `osc` object (OSC WP4): each member's range and
    # vocabulary, addresses parsed strictly and stored canonically, lists
    # refused whole, and a PATCH merged member by member.
    add_executable(liveplay-server-config-tests
        tests/server_config_test.cpp
        src/core/server_config.cpp
        src/logger.cpp
    )
    target_include_directories(liveplay-server-config-tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(liveplay-server-config-tests
        PRIVATE liveplay-osc-core nlohmann_json::nlohmann_json Threads::Threads
    )
    add_test(NAME server_config COMMAND liveplay-server-config-tests)
endif()

# ---------------------------------------------------------------------------
# Install rules — used by CI when staging the artifact directory.
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
install(TARGETS liveplay-server RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
