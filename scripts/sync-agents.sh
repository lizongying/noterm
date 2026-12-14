#!/bin/sh
# Sync .agents/{plans,rules,skills,specs} into every AI-tool directory.
# Idempotent: existing correct symlinks are left alone; real files/directories
# are never removed or replaced.
#
#   sh scripts/sync-agents.sh [--root=DIR] [--check]
#
# --check exits 1 when a link is missing or points somewhere else.

set -eu

ROOT="$PWD"
CHECK=0
TOOLS='.cursor .workbuddy .workbuddy-ai .catpaw .trae .trae-cn .qoder .mimocode .deveco .cline .codex'
SUBS='plans rules skills specs'

die() { printf 'sync-agents: %s\n' "$*" >&2; exit 1; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --root) [ "$#" -ge 2 ] || die '--root needs a directory'; ROOT="$2"; shift 2 ;;
        --root=*) ROOT="${1#*=}"; shift ;;
        --check) CHECK=1; shift ;;
        -h|--help)
            cat <<'EOF'
Usage: sh scripts/sync-agents.sh [--root=DIR] [--check]

Creates relative symlinks in each AI-tool directory pointing back to
.agents/{plans,rules,skills,specs}. Never overwrites real files/directories.
EOF
            exit 0 ;;
        *) die "unknown option: $1" ;;
    esac
done

[ -d "$ROOT" ] || die "root not found: $ROOT"
for sub in $SUBS; do
    [ -d "$ROOT/.agents/$sub" ] || die "missing .agents/$sub in $ROOT"
done

MISSING=0
for tool in $TOOLS; do
    for sub in $SUBS; do
        link="$ROOT/$tool/$sub"
        want="../.agents/$sub"
        if [ -L "$link" ]; then
            if [ "$(readlink "$link")" = "$want" ]; then
                continue
            fi
            if [ "$CHECK" -eq 1 ]; then
                printf 'WRONG  %s -> %s (want %s)\n' "$link" "$(readlink "$link")" "$want"
                MISSING=$((MISSING + 1))
                continue
            fi
            rm -f "$link"
            ln -s "$want" "$link"
            printf 'fixed  %s\n' "$link"
        elif [ -e "$link" ]; then
            printf 'SKIP   %s (real file/directory, left untouched)\n' "$link"
            if [ "$CHECK" -eq 1 ]; then MISSING=$((MISSING + 1)); fi
        else
            if [ "$CHECK" -eq 1 ]; then
                printf 'MISS   %s\n' "$link"
                MISSING=$((MISSING + 1))
                continue
            fi
            mkdir -p "$ROOT/$tool"
            ln -s "$want" "$link"
            printf 'linked %s\n' "$link"
        fi
    done
done

if [ "$CHECK" -eq 1 ]; then
    if [ "$MISSING" -ne 0 ]; then
        printf 'sync-agents: %d link(s) need attention\n' "$MISSING" >&2
        exit 1
    fi
    printf 'ok: all agent links point to .agents/\n'
else
    printf 'ok: .agents synced to %s tool directories\n' "$(printf '%s\n' $TOOLS | wc -l | tr -d ' ')"
fi
