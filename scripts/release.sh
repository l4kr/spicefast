#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
NAME="spicefast"
REPO="l4kr/spicefast"
ASSET="out/spicefast.dll"
DRY_RUN=false
REQUESTED_VERSION=""
NOTES_FILE=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --dry-run) DRY_RUN=true; shift ;;
        --version)
            [ "$#" -ge 2 ] || { echo '--version requires major.minor.patch.' >&2; exit 1; }
            REQUESTED_VERSION="$2"
            shift 2
            ;;
        --notes)
            [ "$#" -ge 2 ] || { echo '--notes requires a Markdown file.' >&2; exit 1; }
            NOTES_FILE="$(cd -- "$(dirname -- "$2")" && pwd)/$(basename -- "$2")"
            shift 2
            ;;
        --help)
            echo 'Usage: ./release.sh [--dry-run] [--version major.minor.patch] [--notes notes.md]'
            echo 'Builds what is committed on main, tags the next version (1.2.9 becomes 1.3.0, 1.9.9 becomes 2.0.0) and publishes spicefast.dll as a GitHub release.'
            exit 0
            ;;
        *) echo "Unknown argument: $1" >&2; exit 1 ;;
    esac
done
[ -z "$NOTES_FILE" ] || [ -s "$NOTES_FILE" ] || { echo "Release notes file is missing or empty: $NOTES_FILE" >&2; exit 1; }
[ "$(git branch --show-current)" = main ] || { echo 'Run releases from the main branch.' >&2; exit 1; }
LOCK="$(git rev-parse --path-format=absolute --git-common-dir)/release.lock.d"
mkdir "$LOCK" 2>/dev/null || { echo 'Another release is in progress. Try again in a minute.' >&2; exit 1; }
trap 'rmdir "$LOCK"' EXIT
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
    echo 'Uncommitted changes would not be part of the release. Commit or remove them first:' >&2
    git status --short --untracked-files=no >&2
    exit 1
fi
git fetch --quiet --tags origin main
if [ "$(git rev-parse HEAD)" != "$(git rev-parse origin/main)" ] && git merge-base --is-ancestor HEAD origin/main; then
    if "$DRY_RUN"; then
        echo "GitHub's main has commits this checkout lacks; a real release pulls them first."
    else
        git merge --ff-only --quiet origin/main
        echo "Pulled GitHub's main into the local main."
    fi
elif [ "$(git rev-parse HEAD)" != "$(git rev-parse origin/main)" ]; then
    echo "The local main and GitHub's main differ. Push or reconcile them before releasing." >&2
    exit 1
fi
PY="$(command -v python3 >/dev/null 2>&1 && python3 -c 'print(1)' >/dev/null 2>&1 && echo python3 || echo python)"
NEXT="$(git tag --list 'v*' | "$PY" -c '
import re,sys
pattern=r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.([0-9])"
released=[tuple(map(int,m.groups())) for t in sys.stdin if (m:=re.fullmatch("v"+pattern,t.strip()))]
requested=sys.argv[1]
if requested:
    if not re.fullmatch(pattern,requested):
        sys.exit("The requested version must be major.minor.patch, with patch between 0 and 9")
    if released and tuple(map(int,requested.split("."))) <= max(released):
        sys.exit("The requested version must be above every released version")
    print(requested)
elif not released:
    print("1.0.0")
else:
    major,minor,patch=max(released)
    print(f"{major}.{minor}.{patch+1}" if patch < 9 else f"{major}.{minor+1}.0" if minor < 9 else f"{major+1}.0.0")
' "$REQUESTED_VERSION")"
TAG="v$NEXT"
if git rev-parse -q --verify "refs/tags/$TAG" >/dev/null; then
    echo "$TAG already exists." >&2
    exit 1
fi
PREVIOUS="$(git describe --tags --abbrev=0 --match 'v*' HEAD 2>/dev/null || true)"
if [ -n "$PREVIOUS" ] && [ -z "$(git rev-list "$PREVIOUS..HEAD")" ]; then
    echo "Nothing new on main since $PREVIOUS." >&2
    exit 1
fi
NOTES="$(mktemp)"
trap 'rmdir "$LOCK"; rm -f "$NOTES"' EXIT
if [ -n "$NOTES_FILE" ]; then
    cp "$NOTES_FILE" "$NOTES"
else
    RANGE=HEAD
    [ -z "$PREVIOUS" ] || RANGE="$PREVIOUS..HEAD"
    git log --no-merges --format='- %s' "$RANGE" > "$NOTES"
fi
echo "Next release: $TAG"
if "$DRY_RUN"; then
    echo 'Dry run: nothing was built, tagged or pushed. Notes:'
    cat "$NOTES"
    exit 0
fi
rm -f "$ASSET"
cmd.exe //c "$(cygpath -w "$ROOT/build.cmd")"
[ -s "$ASSET" ] || { echo "The build did not produce $ASSET." >&2; exit 1; }
git tag -a "$TAG" -m "$NAME $NEXT" HEAD
if ! git push --quiet origin "refs/tags/$TAG"; then
    echo "Pushing $TAG failed. The local tag remains; after fixing it, retry: git push origin refs/tags/$TAG" >&2
    exit 1
fi
gh release create "$TAG" "$ASSET" --repo "$REPO" --title "$NAME $NEXT" --notes-file "$NOTES" --draft
gh release view "$TAG" --repo "$REPO" --json assets --jq '.assets[].name' | grep -qx "$(basename "$ASSET")" || { echo "The draft release is missing $(basename "$ASSET"); it stays a draft." >&2; exit 1; }
gh release edit "$TAG" --repo "$REPO" --draft=false --latest >/dev/null
echo "Released $TAG: https://github.com/$REPO/releases/tag/$TAG"
