#!/bin/sh
# release-notes.sh TAG: print the change list of the release notes, one line per commit since
# the previous vX.Y.Z tag (or, for the nightly tag, since the previous nightly).  Run it in a
# full clone, with TAG's commit checked out.
set -eu

TAG=$1
LIMIT=100

if [ "$TAG" = nightly ]; then
    PREVIOUS=$(git rev-parse --verify --quiet 'refs/tags/nightly^{commit}' || true)
    HEADING="Changes since the previous nightly"
else
    PREVIOUS=$(git describe --tags --match 'v[0-9]*' --abbrev=0 HEAD^ 2>/dev/null || true)
    HEADING="Changes${PREVIOUS:+ since $PREVIOUS}"
fi
RANGE=${PREVIOUS:+$PREVIOUS..}HEAD
COUNT=$(git rev-list --no-merges --count "$RANGE")

printf '## %s\n\n' "$HEADING"
if [ "$COUNT" -eq 0 ]; then
    echo "- No commits since the previous release"
else
    git log --no-merges --format='- %s (%h)' -n "$LIMIT" "$RANGE"
    [ "$COUNT" -le "$LIMIT" ] || echo "- and $((COUNT - LIMIT)) earlier commits"
fi
