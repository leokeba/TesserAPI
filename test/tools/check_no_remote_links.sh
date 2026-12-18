#!/usr/bin/env bash
# Fail when an app without remote nodes links remote or datagram code.
#
# The rule (docs/DESIGN.md, the remote_loopback.cpp line in the file list):
# the request handler calls only a remote node's virtuals, so an application
# that constructs no RemoteNode links no remote code. The self-loopback
# regression (TesserAPI 0618562..3ee3199) called RemoteNode's non-virtual
# members (knownDeviceId, relayWith, route) from api_resolve.cpp instead:
# the HTTP example grew 23.5 KB on esp32c3 (0xf56e0 to 0xfb2e0) and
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
# One exception, and it is the core's own: api_render.cpp's schema path calls
# RemoteNode's accessors for every node type (mirrorLevel at api_render.cpp:53;
# mirrored, routes, route, device, group at api_render.cpp:479-505), so those
# six are linked even in an app without remote nodes and are allowed by name.
# Every other tesser::RemoteNode:: symbol -- knownDeviceId, relayWith,
# forward, loopback, mirror, detach, replaceOfflineRoute, the vtable -- fails:
# that is remote code in the image.

set -euo pipefail

build=${1:?usage: check_no_remote_links.sh BUILD_DIR}
elf=$build/tesser_http_api.elf
if [ ! -f "$elf" ]; then
    echo "error: no $elf (build examples/idf/http_api first)" >&2
    exit 2
fi

target=$(sed -n 's/^CONFIG_IDF_TARGET="\(.*\)"/\1/p' "$build/sdkconfig" | head -1)
case $target in
    esp32 | esp32s2 | esp32s3) nm=xtensa-esp32-elf-nm ;;
    esp32c2 | esp32c3 | esp32c5 | esp32c6 | esp32h2 | esp32p4) nm=riscv32-esp-elf-nm ;;
    *)
        echo "error: unknown target '$target' in $build/sdkconfig" >&2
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

# The RemoteNode accessors api_render.cpp's schema path calls for every node
# (see the header comment); anything else in those groups is remote code.
allowed="mirrorLevel mirrored routes route device group"

hits=$(printf '%s\n' "$defined" |
    grep -E 'tesser::RemoteNode::|tesser::DatagramEndpoint::|tesser::detail::CallTable|tesser::detail::Mounter|tesser::UdpLink' || true)

bad=""
kept=0
while IFS= read -r line; do
    [ -n "$line" ] || continue
    case $line in
        *tesser::RemoteNode::*)
            method=${line#*tesser::RemoteNode::}
            method=${method%%\(*}
            method=${method%%\[*}
            case " $allowed " in
                *" $method "*) kept=$((kept + 1)) ;;
                *) bad+="$line"$'\n' ;;
            esac
            ;;
        *) bad+="$line"$'\n' ;;
    esac
done <<<"$hits"

if [ -n "$bad" ]; then
    echo "error: the $target build of examples/idf/http_api links remote or datagram code:" >&2
    printf '%s' "$bad" >&2
    echo >&2
    echo "An app without remote nodes links none of these (docs/DESIGN.md, the" >&2
    echo "remote_loopback.cpp line: the request handler calls only a remote node's" >&2
    echo "virtuals). The six tesser::RemoteNode:: accessors api_render.cpp's schema" >&2
    echo "path calls are allowed by name; everything else in those groups is the" >&2
    echo "code 0618562..3ee3199 pulled into every application, and b5852da moved" >&2
    echo "out of the request path. If the example now uses one of them on purpose," >&2
    echo "guard only the rest and say so in this script." >&2
    exit 1
fi

echo "ok: the $target build links no remote or datagram code" \
    "($kept schema-path RemoteNode accessor(s) allowed, $elf)"