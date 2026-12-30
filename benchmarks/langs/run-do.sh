#!/usr/bin/env bash
# Provision a temporary DigitalOcean Dedicated CPU Droplet (linux-x64),
# run the immutable benchmark Docker image strictly sequentially, download
# results-linux-x64.json and RESULTS-LINUX-X64.md, and unconditionally destroy
# the Droplet on exit.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

IMAGE="${BENCH_IMAGE:-tinfold-bench-linux-x64:local}"
DO_REGION="${DO_REGION:-sfo2}"
DO_SIZE="${DO_SIZE:-c-8}"
DO_IMAGE="${DO_IMAGE:-ubuntu-24-04-x64}"
DO_CONTEXT="${DO_CONTEXT:-tinfold-bench}"
SSH_PUB="${SSH_PUB:-$HOME/.ssh/id_ed25519.pub}"
SSH_KEY="${SSH_KEY:-$HOME/.ssh/id_ed25519}"
ROUNDS="${ROUNDS:-5}"
HTTP_REPEATS="${HTTP_REPEATS:-5}"
HTTP_WORKERS="${HTTP_WORKERS:-4}"
SKIP_BUILD="${SKIP_BUILD:-0}"

DOCTL=(doctl)
if [ -z "${DIGITALOCEAN_ACCESS_TOKEN:-}" ]; then
    if ! doctl auth list 2>/dev/null | awk '{print $1}' | grep -Fxq "$DO_CONTEXT"; then
        echo "DigitalOcean auth context '$DO_CONTEXT' not found and DIGITALOCEAN_ACCESS_TOKEN is unset." >&2
        echo "Initialize it with 'doctl auth init --context $DO_CONTEXT' or set DO_CONTEXT / DIGITALOCEAN_ACCESS_TOKEN." >&2
        exit 1
    fi
    DOCTL=(doctl --context "$DO_CONTEXT")
fi

DROPLET_NAME=""
DROPLET_ID=""
TEMP_SSH_KEY_ID=""

cleanup() {
    local rc=$?
    set +e
    if [ -z "$DROPLET_ID" ] && [ -n "$DROPLET_NAME" ]; then
        DROPLET_ID="$("${DOCTL[@]}" compute droplet list --format ID,Name --no-header 2>/dev/null | awk -v n="$DROPLET_NAME" '$2 == n {print $1; exit}')"
    fi
    if [ -n "$DROPLET_ID" ]; then
        echo "== Cleaning up temporary Droplet $DROPLET_ID..." >&2
        "${DOCTL[@]}" compute droplet delete --force "$DROPLET_ID" >&2 || \
            echo "WARNING: failed to delete Droplet $DROPLET_ID — delete manually!" >&2
    fi
    if [ -n "$TEMP_SSH_KEY_ID" ]; then
        echo "== Cleaning up temporary SSH key $TEMP_SSH_KEY_ID..." >&2
        "${DOCTL[@]}" compute ssh-key delete --force "$TEMP_SSH_KEY_ID" >&2 || true
    fi
    exit "$rc"
}
trap cleanup EXIT INT TERM

if [ ! -f "$SSH_PUB" ] || [ ! -f "$SSH_KEY" ]; then
    echo "SSH key pair not found at $SSH_KEY / $SSH_PUB" >&2
    exit 1
fi

echo "== Verifying DigitalOcean API auth..."
"${DOCTL[@]}" account get --format Email,Status

if [ "$SKIP_BUILD" != "1" ]; then
    GIT_SHA="$(git -C "$REPO_ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
    echo "== Building $IMAGE (linux/amd64, git=$GIT_SHA)..."
    docker build --platform linux/amd64 \
        --build-arg "GIT_SHA=$GIT_SHA" \
        -f "$SCRIPT_DIR/Dockerfile.linux-x64" \
        -t "$IMAGE" \
        "$REPO_ROOT"
fi

# Resolve or import SSH key by MD5 fingerprint (DigitalOcean format).
FINGERPRINT="$(ssh-keygen -E md5 -lf "$SSH_PUB" | awk '{print $2}' | sed 's/^MD5://')"
SSH_KEY_ID="$("${DOCTL[@]}" compute ssh-key list --format ID,FingerPrint --no-header | awk -v fp="$FINGERPRINT" '$2 == fp {print $1; exit}')"
if [ -z "$SSH_KEY_ID" ]; then
    KEY_NAME="tinfold-bench-$(date -u +%Y%m%d%H%M%S)"
    echo "== Importing temporary SSH key $KEY_NAME ($FINGERPRINT)..."
    SSH_KEY_ID="$("${DOCTL[@]}" compute ssh-key import "$KEY_NAME" --public-key-file "$SSH_PUB" --format ID --no-header)"
    TEMP_SSH_KEY_ID="$SSH_KEY_ID"
else
    echo "== Reusing existing DO SSH key ID $SSH_KEY_ID ($FINGERPRINT)"
fi

DROPLET_NAME="tinfold-bench-x64-$(date -u +%Y%m%d%H%M%S)"
echo "== Creating temporary Droplet $DROPLET_NAME ($DO_SIZE in $DO_REGION, $DO_IMAGE)..."
DROPLET_ID="$("${DOCTL[@]}" compute droplet create "$DROPLET_NAME" \
    --region "$DO_REGION" \
    --size "$DO_SIZE" \
    --image "$DO_IMAGE" \
    --ssh-keys "$SSH_KEY_ID" \
    --format ID \
    --no-header)"
if [ -z "$DROPLET_ID" ]; then
    echo "Failed to capture Droplet ID after create." >&2
    exit 1
fi
echo "== Droplet created: id=$DROPLET_ID; waiting for active status and IPv4..."
DROPLET_IP=""
for i in $(seq 1 60); do
    INFO="$("${DOCTL[@]}" compute droplet get "$DROPLET_ID" --format Status,PublicIPv4 --no-header)"
    STATUS="$(echo "$INFO" | awk '{print $1}')"
    IP="$(echo "$INFO" | awk '{print $2}')"
    if [ "$STATUS" = "active" ] && [ -n "$IP" ]; then
        DROPLET_IP="$IP"
        break
    fi
    sleep 3
done
if [ -z "$DROPLET_IP" ]; then
    echo "Timed out waiting for Droplet $DROPLET_ID to become active with an IPv4 address." >&2
    exit 1
fi
echo "== Droplet ready: id=$DROPLET_ID ip=$DROPLET_IP"

SSH_OPTS=(-i "$SSH_KEY" -o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=10)
echo "== Waiting for SSH on $DROPLET_IP..."
for i in $(seq 1 30); do
    if ssh "${SSH_OPTS[@]}" "root@$DROPLET_IP" "true" 2>/dev/null; then
        break
    fi
    sleep 3
    if [ "$i" -eq 30 ]; then
        echo "Timed out waiting for SSH on $DROPLET_IP" >&2
        exit 1
    fi
done

echo "== Installing Docker on $DROPLET_IP..."
ssh "${SSH_OPTS[@]}" "root@$DROPLET_IP" "export DEBIAN_FRONTEND=noninteractive && apt-get update -qq && apt-get install -y -qq docker.io >/dev/null && systemctl enable --now docker && mkdir -p /root/bench-out && chmod 777 /root/bench-out"

echo "== Streaming $IMAGE to $DROPLET_IP..."
docker save "$IMAGE" | gzip -1 | ssh "${SSH_OPTS[@]}" "root@$DROPLET_IP" "gunzip | docker load"

echo "== Running strictly sequential benchmark suite (rounds=$ROUNDS, http_repeats=$HTTP_REPEATS, workers=$HTTP_WORKERS)..."
ssh "${SSH_OPTS[@]}" "root@$DROPLET_IP" \
    "docker run --rm --init --ulimit nofile=65536:65536 -v /root/bench-out:/out '$IMAGE' --rounds '$ROUNDS' --http-repeats '$HTTP_REPEATS' --http-workers '$HTTP_WORKERS' --out-dir /out"

echo "== Downloading results..."
scp "${SSH_OPTS[@]}" "root@$DROPLET_IP:/root/bench-out/results.json" "$SCRIPT_DIR/results-linux-x64.json"
scp "${SSH_OPTS[@]}" "root@$DROPLET_IP:/root/bench-out/RESULTS.md" "$SCRIPT_DIR/RESULTS-LINUX-X64.md"

echo "== Results saved:"
ls -lh "$SCRIPT_DIR/results-linux-x64.json" "$SCRIPT_DIR/RESULTS-LINUX-X64.md"
