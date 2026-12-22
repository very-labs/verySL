#!/usr/bin/env bash
# Prove that the patch round-trip tests can actually fail.
#
# A test that passes proves little on its own: it also has to fail when the code it
# covers is broken. This script breaks one fix at a time, rebuilds, and requires the
# suite to report at least the expected number of failed checks. A mutation that still
# passes means the test has no discriminating power over that fix.
#
# Usage: scripts/mutate-check.sh [--build-dir DIR] [--test TARGET]
set -uo pipefail

BUILD_DIR=build
TEST_TARGET=test_patch_invert
while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --test) TEST_TARGET="$2"; shift 2 ;;
        -h|--help) sed -n '2,9p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

cd "$(dirname "$0")/.." || exit 1

if [ -n "$(git status --porcelain -- src tests)" ]; then
    echo "refusing to run: src/ or tests/ has uncommitted changes (a mutation would eat them)" >&2
    exit 2
fi

restore() { git checkout -- src tests 2>/dev/null || true; }
trap restore EXIT INT TERM

# Each mutation: a name, the file, an exact snippet that must exist, its replacement,
# and how many checks are expected to fail once it is applied.
run_mutation() {
    local name="$1" file="$2" snippet="$3" replacement="$4" expected="$5"

    python3 - "$file" "$snippet" "$replacement" <<'PY'
import sys
path, snippet, replacement = sys.argv[1], sys.argv[2], sys.argv[3]
with open(path, encoding='utf-8') as f:
    text = f.read()
if snippet not in text:
    sys.stderr.write("mutation anchor not found\n")
    sys.exit(3)
with open(path, 'w', encoding='utf-8') as f:
    f.write(text.replace(snippet, replacement, 1))
PY
    if [ $? -ne 0 ]; then
        printf '%-34s ANCHOR MISSING (the code moved; update this script)\n' "$name"
        restore
        return 1
    fi

    if ! cmake --build "$BUILD_DIR" --target "$TEST_TARGET" -j 4 >/dev/null 2>&1; then
        printf '%-34s BUILD FAILED (mutation did not compile)\n' "$name"
        restore
        return 1
    fi

    local out failed
    local bin="$BUILD_DIR/$TEST_TARGET"
    case "$bin" in /*) ;; *) bin="./$bin" ;; esac
    out=$("$bin" 2>&1)
    failed=$(printf '%s\n' "$out" | grep -c '^\[FAIL\]')
    restore

    if [ "$failed" -ge "$expected" ]; then
        printf '%-34s ok    %s check(s) failed\n' "$name" "$failed"
        return 0
    fi
    printf '%-34s BAD   expected >= %s, got %s -- the test cannot see this defect\n' \
        "$name" "$expected" "$failed"
    return 1
}

status=0
run_mutation "inverse ids not translated" \
    src/model/src/diff.cpp \
'        if (iop.entry_id != kNullId) {
            auto it = invert_id_map.find(iop.entry_id);
            if (it != invert_id_map.end()) iop.entry_id = it->second;
        }' \
'        if (false) {
        }' 3 || status=1

run_mutation "replace drops the shared tail" \
    src/model/src/diff.cpp \
'                if (op.shared_tail != kNoSharedTail) {
                    if (op.shared_tail >= shared_tail_ids.size() ||
                        shared_tail_ids[op.shared_tail] == kNullId) {
                        throw std::runtime_error("apply_patch: shared tail index out of range");
                    }
                    doc.entries[ne].tail =
                        doc.clone_tail_from(shared_arena, shared_tail_ids[op.shared_tail]);
                }
                if (op.entry_id != kNullId) id_map[op.entry_id] = ne;' \
'                if (op.entry_id != kNullId) id_map[op.entry_id] = ne;' 1 || status=1

# The remaining mutations guard older fixes. They are kept here so a refactor cannot
# quietly remove the discrimination these tests were written to provide.

run_mutation "move source id not recorded" \
    src/model/src/diff.cpp \
'        mv.src_entry_id = patch.ops[d.op_index].entry_id;' \
'        mv.src_entry_id = kNullId;' 1 || status=1

run_mutation "delete addressed by position again" \
    src/model/src/diff.cpp \
'                const size_t idx = idx_of_id(op.entry_id);' \
'                const size_t idx = std::min<size_t>(op.index, st.entries.size() - 1);' 1 || status=1

# The last mutation's objects are still in the build tree even though the sources are
# restored, so rebuild before reporting a clean tree.
restore
cmake --build "$BUILD_DIR" --target "$TEST_TARGET" -j 4 >/dev/null 2>&1

echo
if [ "$status" -eq 0 ]; then
    echo "all mutations were detected"
else
    echo "at least one mutation went unnoticed -- those tests do not prove anything yet"
fi
exit "$status"
