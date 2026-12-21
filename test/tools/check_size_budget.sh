#!/usr/bin/env bash
# Fail when the HTTP example's image grows over its committed size budget.
#
# The budgets live in examples/idf/http_api/size-budget.json: one entry per
# pinned ESP-IDF branch and target of the CI matrix (not 'latest', which
# moves), each the app image's size in bytes -- tesser_http_api.bin, the
# "binary size" line of the build log -- as CI measured it at a5b03fa, the
# first commit whose link guard (check_no_remote_links.sh) passed in CI.
# Take an entry from a CI log only: a local or container build uses another
# ESP-IDF than the release branch CI checks out. Nothing watched
# the size after 0618562..3ee3199 put 23.5 KB (esp32c3) into every app and
# overflowed the 1 MB partition on ESP-IDF master; this is what watches it.
#
# The check fails when the image is more than slack_bytes (1024) over its
# budget. Growth is fine -- it has to be a decision: raise the budget in a
# commit that gives the reason, what grew and why it stays.
#
# Usage: test/tools/check_size_budget.sh BUILD_DIR BUDGET_JSON IDF TARGET [SLACK]
#   BUILD_DIR    an idf.py build of examples/idf/http_api
#   BUDGET_JSON  the size-budget.json to check against
#   IDF          the ESP-IDF version of the build (a CI matrix branch, e.g. release-v5.4)
#   TARGET       the build target (esp32, esp32c3)
#   SLACK        bytes over the budget allowed (default: slack_bytes from the
#                json, 1024 when it has none)
#
# In CI the step runs inside the IDF container next to the build (the
# action's command), from examples/idf/http_api:
#   bash ../../../test/tools/check_size_budget.sh build size-budget.json release-v5.4 esp32c3

set -euo pipefail

build=${1:?usage: check_size_budget.sh BUILD_DIR BUDGET_JSON IDF TARGET [SLACK]}
budget_file=${2:?usage: check_size_budget.sh BUILD_DIR BUDGET_JSON IDF TARGET [SLACK]}
idf=${3:?usage: check_size_budget.sh BUILD_DIR BUDGET_JSON IDF TARGET [SLACK]}
target=${4:?usage: check_size_budget.sh BUILD_DIR BUDGET_JSON IDF TARGET [SLACK]}
slack_arg=${5:-}

bin=$build/tesser_http_api.bin
if [ ! -f "$bin" ]; then
    echo "error: no $bin (build examples/idf/http_api first)" >&2
    exit 2
fi
size=$(wc -c <"$bin" | tr -d " ")  # BSD wc pads the count with spaces
if [ ! -f "$budget_file" ]; then
    echo "error: no $budget_file" >&2
    exit 2
fi

# The entry for this branch and target, and the slack. An empty budget (a
# null or missing entry) means the number has not been taken from CI yet.
if ! conf=$(python3 - "$budget_file" "$idf" "$target" <<'PY'
import json
import sys

with open(sys.argv[1]) as f:
    doc = json.load(f)
budget = doc.get("images", {}).get(sys.argv[2] + "/" + sys.argv[3])
print("" if budget is None else budget)
print(doc.get("slack_bytes", 1024))
PY
); then
    echo "error: cannot read $budget_file as JSON" >&2
    exit 2
fi
budget=$(printf '%s\n' "$conf" | sed -n 1p)
slack=$(printf '%s\n' "$conf" | sed -n 2p)
if [ -n "$slack_arg" ]; then
    slack=$slack_arg
fi
case $slack in
    '' | *[!0-9]*)
        echo "error: $budget_file: slack_bytes must be a number" >&2
        exit 2
        ;;
esac
case $budget in
    '') ;;  # not filled yet: handled below
    *[!0-9]*)
        echo "error: $budget_file: the images entries are byte counts" >&2
        exit 2
        ;;
esac

if [ -z "$budget" ]; then
    echo "note: no size budget for $idf/$target in $budget_file;"
    echo "  the check passes until the number is filled from a CI run's"
    echo "  esp-idf job (its build log prints \"binary size\"). Image: $size bytes."
    exit 0
fi

limit=$((budget + slack))
if [ "$size" -gt "$limit" ]; then
    echo "error: the $idf/$target image is $size bytes, more than $slack over" >&2
    echo "its $budget-byte budget (limit $limit)." >&2
    echo "Raise the budget in $budget_file in a commit that gives the reason:" >&2
    echo "what grew, and why it stays. The number to commit is the \"binary" >&2
    echo "size\" line of the build log (tesser_http_api.bin's size)." >&2
    exit 1
fi
echo "ok: the $idf/$target image is $size bytes, budget $budget + $slack slack, $((limit - size)) B to spare"