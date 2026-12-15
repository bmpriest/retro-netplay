# Netplay's engine for Android, built by a front end's own NDK build (Strudel adds
# this with add_subdirectory, as it does shim/android). The source list follows
# netplay-broker.elf's in app/makefile; NETPLAY_ANDROID finds cores through a pak
# layout the front end makes (system_core_path in netsetup.c).
#
# Output: netplay_engine_core, a static library. The broker's main is np_broker_main:
# the front end runs it on a thread of its own process, with NETPLAY_PAK,
# NETPLAY_STATE and PLATFORM=android set, and it returns when the session file
# goes. JNI glue is the front end's, since it names the front end's classes.
set(NP_APP "${CMAKE_CURRENT_LIST_DIR}/..")
set(NP_SHIM "${NP_APP}/../shim")

add_library(netplay_engine_core STATIC
    ${NP_APP}/broker.c ${NP_APP}/netsetup.c ${NP_APP}/linkreq.c ${NP_APP}/cableproto.c
    ${NP_APP}/engines.c ${NP_APP}/internet.c ${NP_APP}/sessionlink.c
    ${NP_SHIM}/inet.c ${NP_SHIM}/turn.c ${NP_SHIM}/pipe.c ${NP_SHIM}/enet_unix.c
    ${NP_SHIM}/vendor/monocypher/monocypher.c
    ${NP_SHIM}/vendor/enet/callbacks.c ${NP_SHIM}/vendor/enet/compress.c
    ${NP_SHIM}/vendor/enet/host.c ${NP_SHIM}/vendor/enet/list.c
    ${NP_SHIM}/vendor/enet/packet.c ${NP_SHIM}/vendor/enet/peer.c
    ${NP_SHIM}/vendor/enet/protocol.c)

target_include_directories(netplay_engine_core PUBLIC ${NP_APP})
target_include_directories(netplay_engine_core PRIVATE
    ${NP_SHIM} ${NP_SHIM}/include ${NP_SHIM}/vendor/enet/include)

target_compile_definitions(netplay_engine_core PRIVATE
    NETPLAY_ANDROID PLATFORM="android" main=np_broker_main)

# -O2 even in a debug build, as for the shim.
target_compile_options(netplay_engine_core PRIVATE -std=gnu99 -O2 -fPIC -Wall
    -Wno-unused-parameter -Wno-unused-function -Wno-unused-command-line-argument)

target_link_libraries(netplay_engine_core PUBLIC dl)
