#!/bin/sh
# Create a Gitea release for the current tag and attach firmware binaries.
# Requires one of: GITEA_TOKEN *** secret), GITHUB_TOKEN (injected).
set -e

TAG_NAME="${GITHUB_REF#refs/tags/}"
REPO="${GITHUB_REPOSITORY}"
VERSION="${BUILD_VERSION:-dev}"
SHA="${GITHUB_SHA}"

# Pick an auth token (never print values)
TOKEN="***
[ -z "$TOKEN" ] && TOKEN="***
if [ -z "$TOKEN" ]; then
    echo "::error::No API token available. Add a GITEA_TOKEN repo secret."
    exit 1
fi

# Debug: print env var NAMES that look auth/server related (values masked)
echo "--- auth-related env var names ---"
env | cut -d= -f1 | grep -iE 'token|auth|gitea|github|server|url' | sort | sed 's/^/  /' || true
echo "--- lengths (not values) ---"
for v in GITHUB_TOKEN GITEA_TOKEN TOKEN AUTH_TOKEN; do
    eval "val=\$${v}"
    if [ -n "$val" ]; then echo "  ${v}: *** (${#val} chars)"; else echo "  ${v}: *** set"; fi
done

# The repo owner/name is masked in GITHUB_REPOSITORY and git remote URL
# inside act runners. Hardcode it since we know the repo.
REPO="swedishborgie/bedrest-esp32"
echo "Using repo: ${REPO}"

# Determine a working API root. GITHUB_SERVER_URL inside act may be the
# in-cluster service URL; probe candidates and pick the first that answers.
API_ROOT=""
for candidate in "$GITHUB_SERVER_URL" "https://git.michaelpowers.net"; do
    [ -z "$candidate" ] && continue
    # Try a simple version endpoint first (no auth needed)
    code=$(curl -s -o /dev/null -w '%{http_code}' \
        "${candidate}/api/v1/version" || true)
    echo "Probe ${candidate}/api/v1/version -> HTTP $code"
    if [ "$code" = "200" ]; then
        # Now try repo endpoint with auth
        # Isolate the failure: unauthenticated repo fetch, token validity,
        # and response headers (who is generating errors?).
        code=$(curl -s -o /dev/null -w '%{http_code}' \
            "${candidate}/api/v1/repos/${REPO}" || true)
        echo "Probe unauthenticated repos -> HTTP $code"
        code=$(curl -s -o /dev/null -w '%{http_code}' \
            -H "Authorization: token ${TOKEN}" \
            "${candidate}/api/v1/user" || true)
        echo "Probe authenticated whoami (/user) -> HTTP $code"
        echo "--- response headers for repos probe ---"
        curl -s -D - -o /dev/null \
            -H "Authorization: token ${TOKEN}" \
            "${candidate}/api/v1/repos/${REPO}" | sed 's/^/  /' || true
        code=$(curl -s -o /dev/null -w '%{http_code}' \
            -H "Authorization: token ${TOKEN}" \
            "${candidate}/api/v1/repos/${REPO}" || true)
        echo "Probe authenticated repos -> HTTP $code"
        if [ "$code" = "200" ]; then
            API_ROOT="${candidate}/api/v1"
            break
        fi
    fi
done
if [ -z "$API_ROOT" ]; then
    echo "::error::No working API root found (checked GITHUB_SERVER_URL and git.michaelpowers.net)"
    exit 1
fi
echo "Using API root: ${API_ROOT}"

AUTH="Authorization: token ${TOKEN}"
JSON_CT="Content-Type: application/json"
BIN_CT="Content-Type: application/octet-stream"

# Build the JSON payload safely with python3 (available in act containers).
PAYLOAD_FILE=$(mktemp)
TAG_NAME="$TAG_NAME" BUILD_VERSION="$VERSION" SHA="$SHA" python3 - <<'PYEOF' > "$PAYLOAD_FILE"
import json, os
body = (
    f"Firmware for XIAO ESP32S3 (build {os.environ['BUILD_VERSION']}, "
    f"commit {os.environ['SHA']}).\n\n"
    "Binaries are also in the container image:\n"
    "  docker create --name fw "
    f"git.michaelpowers.net/swedishborgie/bedrest-esp32:{os.environ['BUILD_VERSION']}\n"
    "  docker cp fw:/src/build/bedrest-esp32.bin .\n"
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
    -H "$AUTH" -H "$JSON_CT" \
    "${API_ROOT}/repos/${REPO}/releases" \
    --data-binary "@${PAYLOAD_FILE}")
echo "Release create: HTTP $CODE"
if [ "$CODE" != "201" ] && [ "$CODE" != "200" ]; then
    echo "Response body:"
    head -c 2000 "$CREATE_FILE"
    echo
fi
rm -f "$PAYLOAD_FILE"

if [ "$CODE" = "201" ] || [ "$CODE" = "200" ]; then
    RID=$(sed -n 's/.*"id"[[:space:]]*:[[:space:]]*\([0-9]*\).*/\1/p' "$CREATE_FILE" | head -1)
else
    RID=$(curl -s -H "$AUTH" "${API_ROOT}/repos/${REPO}/releases/tags/${TAG_NAME}" \
        | sed -n 's/.*"id"[[:space:]]*:[[:space:]]*\([0-9]*\).*/\1/p' | head -1)
fi

if [ -z "$RID" ]; then
    echo "::error::Could not create or find release for ${TAG_NAME}"
    exit 1
fi
echo "Release id: $RID"

# Attach firmware binaries (skip any that already exist)
for f in build/bedrest-esp32.bin \
         build/bootloader/bootloader.bin \
         build/partition_table/partition-table.bin \
         build/ota_data_initial.bin; do
    [ -f "$f" ] || { echo "missing: $f"; continue; }
    NAME=$(basename "$f")
    CODE=$(curl -s -o /dev/null -w '%{http_code}' -X POST \
        -H "$AUTH" -H "$BIN_CT" \
        --data-binary "@${f}" \
        "${API_ROOT}/repos/${REPO}/releases/${RID}/assets?name=${NAME}")
    echo "asset ${NAME}: HTTP $CODE"
done

rm -f "$CREATE_FILE"