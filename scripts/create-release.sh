#!/bin/sh
# Create a GitHub release for the current tag and attach firmware binaries.
# Auth: GH_TOKEN env var — set to secrets.GITHUB_TOKEN in CI (the built-in
# token has contents:write via the job's permissions block; no PAT needed).
set -e

TAG_NAME="${GITHUB_REF#refs/tags/}"
VERSION="${BUILD_VERSION:-dev}"
SHA="${GITHUB_SHA}"

API_ROOT="https://api.github.com"
REPO="${GITHUB_REPOSITORY}"
[ -z "$REPO" ] && { echo "::error::GITHUB_REPOSITORY unset (run inside GitHub Actions)"; exit 1; }

TOKEN="${GH_TOKEN:-$GITHUB_TOKEN}"
if [ -z "$TOKEN" ]; then
    echo "::error::No token available (GH_TOKEN/GITHUB_TOKEN unset)."
    exit 1
fi

AUTH="Authorization: Bearer ${TOKEN}"
ACCEPT="Accept: application/vnd.github+json"
JSON_CT="Content-Type: application/json"
BIN_CT="Content-Type: application/octet-stream"

# Build the JSON payload safely with python3 (available in CI containers).
PAYLOAD_FILE=$(mktemp)
TAG_NAME="$TAG_NAME" BUILD_VERSION="$VERSION" SHA="$SHA" python3 - <<'PYEOF' > "$PAYLOAD_FILE"
import json, os
body = (
    f"Firmware for XIAO ESP32S3 (build {os.environ['BUILD_VERSION']}, "
    f"commit {os.environ['SHA']}).\n\n"
    "Flash with: make flash FLASH_DEVICE=/dev/ttyACM0\n"
)
print(json.dumps({
    "tag_name": os.environ["TAG_NAME"],
    "title": f"BedREST ESP32 {os.environ['TAG_NAME']}",
    "body": body,
    "draft": False,
}))
PYEOF

# Create release; tolerate "already exists" by looking it up.
CREATE_FILE=$(mktemp)
CODE=$(curl -s -o "$CREATE_FILE" -w '%{http_code}' -X POST \
    -H "$AUTH" -H "$ACCEPT" -H "$JSON_CT" \
    "${API_ROOT}/repos/${REPO}/releases" \
    --data-binary "@${PAYLOAD_FILE}")
echo "Release create: HTTP $CODE"
if [ "$CODE" != "201" ] && [ "$CODE" != "200" ]; then
    echo "Response body:"
    head -c 2000 "$CREATE_FILE"
    echo
fi

# GitHub formats JSON with spaces after colons ("id": 123), so match the
# colon and optional whitespace explicitly. Take the FIRST id in the document:
# for a release object that is the release's own id, not a nested author.id.
if [ "$CODE" = "201" ] || [ "$CODE" = "200" ]; then
    RID=$(grep -oE '"id": ?[0-9]+' "$CREATE_FILE" | head -1 | grep -oE '[0-9]+')
else
    RID=$(curl -s -H "$AUTH" -H "$ACCEPT" \
        "${API_ROOT}/repos/${REPO}/releases/tags/${TAG_NAME}" \
        | grep -oE '"id": ?[0-9]+' | head -1 | grep -oE '[0-9]+')
fi
rm -f "$PAYLOAD_FILE"

if [ -z "$RID" ]; then
    echo "::error::Could not create or find release for ${TAG_NAME}"
    exit 1
fi
echo "Release id: $RID"

# Attach firmware binaries. GitHub serves release-asset uploads from
# uploads.github.com, not api.github.com (hitting the API host 404s).
UPLOAD_ROOT="https://uploads.github.com"
UPLOAD_FAIL=0
for f in build/bedrest-esp32-merged.bin \
         build/bedrest-esp32.bin \
         build/bootloader/bootloader.bin \
         build/partition_table/partition-table.bin \
         build/ota_data_initial.bin; do
    [ -f "$f" ] || { echo "missing: $f"; continue; }
    NAME=$(basename "$f")
    CODE=$(curl -s -o /dev/null -w '%{http_code}' -X POST \
        -H "$AUTH" -H "$ACCEPT" -H "$BIN_CT" \
        --data-binary "@${f}" \
        "${UPLOAD_ROOT}/repos/${REPO}/releases/${RID}/assets?name=${NAME}")
    echo "asset ${NAME}: HTTP $CODE"
    # 201 = uploaded; 422 = asset with this name already exists (fine).
    case "$CODE" in
        201|422) ;;
        *) UPLOAD_FAIL=1 ;;
    esac
done
if [ "$UPLOAD_FAIL" != "0" ]; then
    echo "::error::One or more asset uploads failed"
    exit 1
fi

rm -f "$CREATE_FILE"
