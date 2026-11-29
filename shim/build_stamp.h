/*
 * The commit a binary was built from, as a string the release check reads
 * out of every packaged ELF (tools/check-release.py): a zip may only carry
 * binaries built from the commit it is tagged at. `make shim`, `make app`
 * and `make app-spruce` write build_commit.h first (git rev-parse HEAD, and
 * "-dirty" with uncommitted changes); a build without it says "unknown".
 * Include once per binary, in one source.
 */
#ifndef NETPLAY_BUILD_STAMP_H
#define NETPLAY_BUILD_STAMP_H
#if defined(__has_include)
#if __has_include("build_commit.h")
#include "build_commit.h"
#endif
#endif
#ifndef NETPLAY_BUILD
#define NETPLAY_BUILD "netplay-build:unknown"
#endif
__attribute__((used)) static const char netplay_build_stamp[] = NETPLAY_BUILD;
#endif
