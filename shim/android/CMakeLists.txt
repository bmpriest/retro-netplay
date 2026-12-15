# The shim for Android, built by a front end's own NDK build (Strudel adds this
# with add_subdirectory). The source list and link rules follow shim/makefile.
# Output: libnetplay_shim.so, in the app's native library directory.
set(NP_SHIM "${CMAKE_CURRENT_LIST_DIR}/..")

add_library(netplay_shim SHARED
    ${NP_SHIM}/shim.c ${NP_SHIM}/netlink.c ${NP_SHIM}/raproto.c ${NP_SHIM}/overlay.c
    ${NP_SHIM}/sha256.c ${NP_SHIM}/romscan.c ${NP_SHIM}/inet.c ${NP_SHIM}/turn.c
    ${NP_SHIM}/pipe.c ${NP_SHIM}/enet_unix.c ${NP_SHIM}/vendor/monocypher/monocypher.c
    ${NP_SHIM}/vendor/enet/callbacks.c ${NP_SHIM}/vendor/enet/compress.c
    ${NP_SHIM}/vendor/enet/host.c ${NP_SHIM}/vendor/enet/list.c
    ${NP_SHIM}/vendor/enet/packet.c ${NP_SHIM}/vendor/enet/peer.c
    ${NP_SHIM}/vendor/enet/protocol.c)

target_include_directories(netplay_shim PRIVATE
    ${NP_SHIM} ${NP_SHIM}/include ${NP_SHIM}/vendor/enet/include)

# -O2 even in a debug build: Gradle's Debug is -O0, and the shim's timing is
# part of what a session tests.
target_compile_options(netplay_shim PRIVATE -std=gnu99 -O2 -fPIC -Wall -Wextra
    -Wno-unused-parameter -Wno-unused-command-line-argument)

target_link_options(netplay_shim PRIVATE
    -Wl,--no-undefined -Wl,-Bsymbolic
    -Wl,--version-script=${NP_SHIM}/shim.map)
set_target_properties(netplay_shim PROPERTIES LINK_DEPENDS ${NP_SHIM}/shim.map)
target_link_libraries(netplay_shim PRIVATE dl z)
