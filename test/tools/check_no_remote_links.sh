#!/usr/bin/env bash
# Fail when an app without remote nodes links remote or datagram code.
#
# The rule (docs/DESIGN.md, the remote_loopback.cpp line in the file list):
# the request handler and the schema path call only a remote node's virtuals,
# so an application that constructs no RemoteNode links no remote code. The
# self-loopback regression (TesserAPI 0618562..3ee3199) called RemoteNode's
# non-virtual members (knownDeviceId, relayWith, route) from api_resolve.cpp
# instead: the HTTP example grew 23.5 KB on esp32c3 (0xf56e0 to 0xfb2e0) and
# overflowed its 1 MB partition on ESP-IDF master in CI. b5852da moved the
# loopback behind the virtual RemoteNode::loopback(); this script checks the
# linked ELF for what that regression links.
#
# Usage: test/tools/check_no_remote_links.sh BUILD_DIR
#
# BUILD_DIR is an idf.py build of examples/idf/http_api (the ELF is
# <BUILD_DIR>/tesser_http_api.elf). Run it where the cross nm is available:
# inside the ESP-IDF environment (the CI step's container has it on PATH), or
# on the bench through idf-env:
#   idf-env test/tools/check_no_remote_links.sh build-httpapi-c3
#
# examples/idf/http_api/main/main.cpp uses only tesser::Api and
# tesser::HttpServer -- no UDP, no remote nodes, no datagram endpoint -- so
# all five guarded groups are checked:
#   tesser::RemoteNode::  tesser::DatagramEndpoint::
#   tesser::detail::CallTable  tesser::detail::Mounter  tesser::UdpLink
# Every symbol in those groups is remote code: no exception is allowed. The
# schema path renders a remote node through the virtuals RemoteNode::writeValue
# and RemoteNode::writeSchemaInfo, as it already did through writeCopy, and
# api_resolve.cpp asks localCopyAt(): before that it called the non-virtual
# accessors mirrorLevel, mirrored, routes, route, device and group, linking
# remote.cpp, remote_routes.cpp and remote_hooks.cpp into every application
# (4.6 KB on esp32c3).

set -euo pipefail

build=${1:?usage: check_no_remote_links.sh BUILD_DIR}
elf=$build/tesser_http_api.elf
if [ ! -f "$elf" ]; then
    echo "error: no $elf (build examples/idf/http_api first)" >&2
    exit 2
fi

# The target from the header ESP-IDF generates in every build directory:
# sdkconfig itself sits in the project directory unless the build passed
# -DSDKCONFIG (CI's builds don't, the bench's do).
config=$build/config/sdkconfig.h
target=$(sed -n 's/^#define CONFIG_IDF_TARGET "\(.*\)"/\1/p' "$config" 2>/dev/null | head -1)
case $target in
    esp32 | esp32s2 | esp32s3) nm=xtensa-esp32-elf-nm ;;
    esp32c2 | esp32c3 | esp32c5 | esp32c6 | esp32h2 | esp32p4) nm=riscv32-esp-elf-nm ;;
    *)
        echo "error: unknown target '$target' in $config" >&2
        exit 2
        ;;
esac

# The cross nm is on PATH inside the ESP-IDF environment; on the bench,
# idf-env runs it there.
if command -v "$nm" >/dev/null 2>&1; then
    run_nm() { "$nm" -C "$elf"; }
elif command -v idf-env >/dev/null 2>&1; then
    run_nm() { idf-env "$nm" -C "$elf"; }
else
    echo "error: $nm is not on PATH and there is no idf-env:" >&2
    echo "run inside the ESP-IDF environment, or through idf-env on the bench" >&2
    exit 2
fi

if ! syms=$(run_nm); then
    echo "error: $nm failed on $elf" >&2
    exit 2
fi
# Defined symbols only: an undefined reference cannot be resolved in a final
# link, and nm prints those without an address.
defined=$(printf '%s\n' "$syms" | grep -E '^[0-9a-fA-F]+ ' || true)
if [ "$(printf '%s\n' "$defined" | grep -c ' tesser::' || true)" -eq 0 ]; then
    echo "error: $elf has no tesser:: symbols: is it stripped?" >&2
    exit 2
fi

hits=$(printf '%s\n' "$defined" |
    grep -E 'tesser::RemoteNode::|tesser::DatagramEndpoint::|tesser::detail::CallTable|tesser::detail::Mounter|tesser::UdpLink' || true)

if [ -n "$hits" ]; then
    echo "error: the $target build of examples/idf/http_api links remote or datagram code:" >&2
    printf '%s\n' "$hits" >&2
    echo >&2
    echo "An app without remote nodes links none of these (docs/DESIGN.md, the" >&2
    echo "remote_loopback.cpp line: the request handler and the schema path call" >&2
    echo "only a remote node's virtuals). The schema path used to call RemoteNode's" >&2
    echo "mirrorLevel, mirrored, routes, route, device and group accessors and" >&2
    echo "linked remote_routes.cpp, remote.cpp and remote_hooks.cpp into every" >&2
    echo "application; those branches now live behind virtuals in remote.cpp. If" >&2
    echo "the example now uses one of these on purpose, say so in this script." >&2
    exit 1
fi

echo "ok: the $target build links no remote or datagram code ($elf)"