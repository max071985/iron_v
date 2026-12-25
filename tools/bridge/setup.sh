#!/usr/bin/env bash
# Iron-V bridge setup (REV-24). Idempotent; never prints passwords or tokens. Steps: tools/bridge/README.md.
#   ./setup.sh               broker users + password file, HA secrets.yaml (before the first start)
#   ./setup.sh ha-mqtt       add the MQTT integration to HA (needs local/ha.token)
#   ./setup.sh http [show]   trusted proxy + login ban for Funnel: trial, check, promote (ha_http.py)
#   ./setup.sh board [addr]  point the board at this broker over REST v1 (default iron-v.local)
#   ./setup.sh funnel        publish HA over Tailscale Funnel, set external_url
#   ./setup.sh google        enable the Google Assistant package (project ID + service account key)
#   ./setup.sh check         retained topics on the broker and the HA light state
set -euo pipefail
cd "$(dirname "$0")"

# podman if installed, else docker; RUNTIME overrides
if [ -z "${RUNTIME:-}" ]; then
    RUNTIME=podman
    if ! command -v podman >/dev/null && command -v docker >/dev/null; then RUNTIME=docker; fi
fi
HA_URL="${HA_URL:-http://127.0.0.1:8123}"
BROKER_PORT=1883
HA_PORT=8123
CRED=local/mqtt.env
TOKEN=local/ha.token
SECRETS=homeassistant/secrets.yaml
SA_KEY=homeassistant/google_service_account.json
GOOGLE_LINK=homeassistant/packages/google_assistant.yaml
ENTITY=light.iron_v
IMAGE="$(sed -n 's/^ *image: *\(.*eclipse-mosquitto.*\)$/\1/p' compose.yaml)"

die() { echo "error: $*" >&2; exit 1; }

load_cred() {
    [ -f "$CRED" ] || die "$CRED missing; run ./setup.sh first"
    # shellcheck disable=SC1090
    . "./$CRED"
}

# Source address this PC uses towards $1 (default: the internet), i.e. its LAN address.
local_ip() { ip -4 route get "${1:-1.1.1.1}" | sed -n 's/.* src \([0-9.]*\).*/\1/p'; }

# Token header for the HA API as a curl header file (keeps the token out of the process list).
auth_header() { printf 'Authorization: Bearer %s\n' "$(cat "$TOKEN")"; }

ha_api() { # method path [curl args]
    local method="$1" path="$2"; shift 2
    curl -sS --noproxy '*' --fail-with-body --max-time 15 -X "$method" -H @<(auth_header) \
        -H 'Content-Type: application/json' "$@" "$HA_URL$path"
}

# ha_http.py inside the HA container; the token travels in the environment, not on a command line.
ha_ws() { HA_TOKEN="$(cat "$TOKEN")" "$RUNTIME" exec -i -e HA_TOKEN ironv-homeassistant python3 - "$@" < ha_http.py; }

# Docker has no `container exists`; inspect works with both
is_running() { [ "$("$RUNTIME" container inspect -f '{{.State.Running}}' "$1" 2>/dev/null)" = true ]; }

set_secret() { # key value
    sed -i "s|^$1:.*|$1: \"$2\"|" "$SECRETS"
}

cmd_init() {
    mkdir -p local mosquitto/data homeassistant/packages
    chmod 700 local

    if [ ! -f "$CRED" ]; then
        (
            umask 077
            {
                echo "MQTT_BOARD_USER=ironv"
                echo "MQTT_BOARD_PASS=$(head -c 18 /dev/urandom | base64 | tr -d '/+=')"
                echo "MQTT_HA_USER=homeassistant"
                echo "MQTT_HA_PASS=$(head -c 18 /dev/urandom | base64 | tr -d '/+=')"
            } > "$CRED"
        )
        echo "created $CRED"
    fi
    load_cred

    # Password file (hashes only), rebuilt when missing or older than the credentials. Written inside the
    # container: after the first start the broker owns mosquitto/ (rootless podman maps it to a sub-UID).
    # mosquitto_passwd -U hashes a user:password file, so no password is a command-line argument; the plain
    # file stays in the throwaway container.
    local rebuilt=
    if [ ! -s mosquitto/passwd ] || [ "$CRED" -nt mosquitto/passwd ]; then
        case "$MQTT_BOARD_PASS$MQTT_HA_PASS" in
            *[:[:space:]]*) die "$CRED: a password must not contain ':' or whitespace" ;;
        esac
        "$RUNTIME" run --rm --env-file "$CRED" -v "$PWD/mosquitto:/m:Z" "$IMAGE" sh -c '
            umask 077 &&
            printf "%s:%s\n" "$MQTT_BOARD_USER" "$MQTT_BOARD_PASS" "$MQTT_HA_USER" "$MQTT_HA_PASS" > /tmp/passwd &&
            mosquitto_passwd -U /tmp/passwd &&
            rm -f /m/passwd && cp /tmp/passwd /m/passwd && chmod 0600 /m/passwd &&
            chown mosquitto:mosquitto /m/passwd' >/dev/null
        echo "mosquitto/passwd: users $MQTT_BOARD_USER, $MQTT_HA_USER"
        rebuilt=1
    fi

    # The file was replaced, not rewritten: a running container holds the old one until it restarts (a stopped
    # one picks up the new file when it starts)
    if is_running ironv-mosquitto; then
        # A container from before the ACL keeps its old mounts, and a restart would not start the broker
        if ! "$RUNTIME" container inspect -f '{{range .Mounts}}{{println .Destination}}{{end}}' ironv-mosquitto |
            grep -qx /ironv/acl; then
            echo "ironv-mosquitto has no ACL yet; re-create it: $RUNTIME compose down && $RUNTIME compose up -d"
        elif [ -n "$rebuilt" ]; then
            "$RUNTIME" restart ironv-mosquitto >/dev/null
            echo "restarted ironv-mosquitto (new password file)"
        fi
    fi

    if [ ! -f "$SECRETS" ]; then
        # Before the file exists: one left with the placeholders is never filled in later
        local addr url
        addr="$(local_ip)" && [ -n "$addr" ] || die "no LAN address; connect this PC and run ./setup.sh again"
        (umask 077; cp homeassistant/secrets.example.yaml "$SECRETS")
        url="http://$addr:$HA_PORT"
        set_secret internal_url "$url"
        set_secret external_url "$url"   # replaced by ./setup.sh funnel
        echo "created $SECRETS (internal_url $url)"
    fi
}

cmd_ha_mqtt() {
    load_cred
    [ -s "$TOKEN" ] || die "save a long-lived HA token in $TOKEN (README step 4)"
    if ha_api GET "/api/config/config_entries/entry?domain=mqtt" | grep -q '"entry_id"'; then
        echo "HA: MQTT integration already configured"
        return
    fi
    local flow_id result
    flow_id="$(ha_api POST /api/config/config_entries/flow -d '{"handler":"mqtt"}' |
        python3 -I -c 'import json,sys; print(json.load(sys.stdin)["flow_id"])')"
    # Broker step of HA's MQTT config flow (fields as in HA 2026.9 mqtt/config_flow.py).
    result="$(PORT="$BROKER_PORT" MQTT_HA_USER="$MQTT_HA_USER" MQTT_HA_PASS="$MQTT_HA_PASS" python3 -I -c '
import json, os
print(json.dumps({"broker": "127.0.0.1", "port": int(os.environ["PORT"]),
                  "username": os.environ["MQTT_HA_USER"], "password": os.environ["MQTT_HA_PASS"],
                  "other_settings": {"set_client_cert": False, "set_ca_cert": "off"}}))' |
        ha_api POST "/api/config/config_entries/flow/$flow_id" --data-binary @-)" ||
        die "HA refused the MQTT flow: $result"
    # Print only the outcome (type, title = broker address, errors); never the entry data.
    printf '%s' "$result" | python3 -I -c '
import json, sys
d = json.load(sys.stdin)
print("HA: MQTT integration", d.get("type"), d.get("title", ""), d.get("errors") or "")'
}

# HTTP status of the GET in the last line, the body before it. $1 is the URL.
http_get() { curl -sS --noproxy '*' --max-time "${2:-10}" -w '\n%{http_code}' "$1"; }

cmd_board() {
    load_cred
    local addr="${1:-iron-v.local}" board_ip host_ip reply device mac answer
    board_ip="$(getent ahostsv4 "$addr" | awk 'NR == 1 { print $1 }')"
    [ -n "$board_ip" ] || die "cannot resolve $addr"
    host_ip="$(local_ip "$board_ip")"
    # Nothing is sent until the address answers like a board. This is no authentication (README).
    reply="$(http_get "http://$board_ip/api/v1/device")" || die "no answer from http://$board_ip/api/v1/device"
    [ "${reply##*$'\n'}" = 200 ] || die "http://$board_ip/api/v1/device: HTTP ${reply##*$'\n'}; is this the board?"
    # device_id comes from the network: checked before it reaches the terminal
    device="$(printf '%s' "${reply%$'\n'*}" | python3 -I -c '
import json, re, sys
d = json.load(sys.stdin).get("device_id")
if not isinstance(d, str) or not re.fullmatch("[A-Za-z0-9_-]{1,64}", d):
    sys.exit(1)
print(d)' 2>/dev/null)" || die "http://$board_ip/api/v1/device has no valid device_id; is this the board?"
    # The MQTT client is an optional firmware module (src/modules/mqtt/README.md): no module, no /api/v1/mqtt
    reply="$(http_get "http://$board_ip/api/v1/mqtt")" || die "no answer from http://$board_ip/api/v1/mqtt"
    case "${reply##*$'\n'}" in
        200) ;;
        404) die "the board's image has no MQTT module; build it with MODULES_ADD=mqtt in .config (src/modules/mqtt/README.md)" ;;
        *)   die "http://$board_ip/api/v1/mqtt: HTTP ${reply##*$'\n'}" ;;
    esac
    mac="$(ip -4 neigh show "$board_ip" 2>/dev/null | sed -n 's/.* lladdr \([0-9a-f:]*\).*/\1/p;q')" || mac=
    echo "board: IP $board_ip, MAC ${mac:-unknown}, device_id $device"
    # A name is answered by whoever claims it on the LAN: confirm before the password goes there
    if [ -z "${1:-}" ]; then
        [ -t 0 ] || die "no terminal to confirm on; check the device and pass its address: ./setup.sh board <ip>"
        read -r -p "send the broker password to this device? [y/N] " answer || answer=
        case "$answer" in y|Y) ;; *) die "nothing sent" ;; esac
    fi
    # Body built by the printf builtin and sent on stdin: the password never appears in a process list.
    # The board answers with its GET view, which has no password (has_password only).
    printf '{"enabled":true,"host":"%s","port":%d,"user":"%s","password":"%s"}' \
        "$host_ip" "$BROKER_PORT" "$MQTT_BOARD_USER" "$MQTT_BOARD_PASS" |
        curl -sS --noproxy '*' --fail-with-body --max-time 10 -H 'Content-Type: application/json' --data-binary @- \
            "http://$board_ip/api/v1/mqtt"
    echo
}

cmd_http() {
    [ -s "$TOKEN" ] || die "save a long-lived HA token in $TOKEN (README step 4)"
    if [ "${1:-}" = show ]; then ha_ws show; return; fi
    ha_ws apply
    echo "waiting for HA to restart with the trial config (promote within 5 min or HA reverts it)"
    local deadline=$((SECONDS + 240)) code
    until ha_ws show 2>/dev/null | grep -q '^active  *pending'; do
        [ "$SECONDS" -lt "$deadline" ] || die "HA did not come back with the trial config"
        sleep 3
    done
    # A forwarded request from localhost (as Funnel sends it) must be accepted; HA answers 400 for an untrusted proxy.
    code="$(curl -s --noproxy '*' -o /dev/null -w '%{http_code}' -H @<(auth_header) -H 'X-Forwarded-For: 203.0.113.9' "$HA_URL/api/")"
    [ "$code" = 200 ] || die "forwarded request got HTTP $code; trial not promoted, HA reverts it in 5 min"
    echo "forwarded request from localhost: HTTP $code"
    ha_ws promote
    ha_ws show
}

# Until the owner account exists, whoever opens HA first can create it: never publish such an instance.
require_onboarded() {
    local reply code
    reply="$(http_get "$HA_URL/api/onboarding" 15)" ||
        die "cannot reach HA at $HA_URL; start it and create the owner account first (README step 3)"
    code="${reply##*$'\n'}"
    # Once every onboarding step is done, HA (2026.9) no longer serves that view after a restart. /auth/providers
    # answers 400 while there is no owner, so it tells a finished HA from a server that just has no such path.
    if [ "$code" = 404 ]; then
        reply="$(http_get "$HA_URL/auth/providers" 15)" || die "cannot reach HA at $HA_URL"
        if [ "${reply##*$'\n'}" != 200 ] || ! printf '%s' "${reply%$'\n'*}" | python3 -I -c '
import json, sys
sys.exit(not isinstance(json.load(sys.stdin).get("providers"), list))' 2>/dev/null; then
            die "cannot tell whether HA at $HA_URL has an owner account; not publishing"
        fi
        return
    fi
    [ "$code" = 200 ] || die "$HA_URL/api/onboarding: HTTP $code; not publishing"
    # [{"step": "user", "done": true}, ...]
    printf '%s' "${reply%$'\n'*}" | python3 -I -c '
import json, sys
sys.exit(not any(s["step"] == "user" and s["done"] is True for s in json.load(sys.stdin)))' 2>/dev/null ||
        die "HA has no owner account yet; create it first (README step 3)"
}

cmd_funnel() {
    command -v tailscale >/dev/null || die "tailscale not installed (README step 1)"
    [ -f "$SECRETS" ] || die "$SECRETS missing; run ./setup.sh first"
    require_onboarded
    # Public https://<pc>.<tailnet>.ts.net:443 -> HA on this PC (trusted proxy 127.0.0.1: ./setup.sh http).
    # On a tailnet without HTTPS/Funnel this prints a one-click enable link and waits for it.
    tailscale funnel --bg "http://127.0.0.1:$HA_PORT"
    local name
    name="$(tailscale status --json | python3 -I -c 'import json,sys; print(json.load(sys.stdin)["Self"]["DNSName"].rstrip("."))')"
    set_secret external_url "https://$name"
    echo "external_url https://$name; restart HA: $RUNTIME restart ironv-homeassistant"
}

cmd_google() {
    [ -f "$SECRETS" ] || die "$SECRETS missing; run ./setup.sh first"
    grep -q '^google_project_id: *"[a-z0-9-]*"$' "$SECRETS" ||
        die "set google_project_id in $SECRETS (README step 7)"
    [ -s "$SA_KEY" ] || die "save the service account key as $SA_KEY (README step 7)"
    chmod 600 "$SA_KEY" "$SECRETS"
    mkdir -p homeassistant/packages
    ln -sfn ../google/google_assistant.yaml "$GOOGLE_LINK"
    echo "Google package enabled; restart HA: $RUNTIME restart ironv-homeassistant"
}

cmd_check() {
    load_cred
    echo "== retained on the broker (ironv/#, homeassistant/#)"
    # Login from a client config file written from stdin, so the password is in no process's arguments
    printf '%s\n' "-u $MQTT_HA_USER" "-P $MQTT_HA_PASS" |
        "$RUNTIME" exec -i ironv-mosquitto sh -c '
            umask 077; d=$(mktemp -d) || exit 1; trap "rm -rf $d" EXIT
            cat > "$d/mosquitto_sub" && XDG_CONFIG_HOME=$d mosquitto_sub -h 127.0.0.1 -p "$1" \
                -t "ironv/#" -t "homeassistant/#" -v --retained-only -W 3' sh "$BROKER_PORT" || true
    [ -s "$TOKEN" ] || { echo "(no $TOKEN: HA state skipped)"; return; }
    echo "== HA $ENTITY"
    ha_api GET "/api/states/$ENTITY" | python3 -I -c '
import json, sys
d = json.load(sys.stdin); a = d["attributes"]
print(d["state"], "brightness", a.get("brightness"), "rgb", a.get("rgb_color"), "mode", a.get("color_mode"),
      "updated", d["last_updated"])'
}

case "${1:-init}" in
    init)    cmd_init ;;
    ha-mqtt) cmd_ha_mqtt ;;
    http)    shift; cmd_http "$@" ;;
    board)   shift; cmd_board "$@" ;;
    funnel)  cmd_funnel ;;
    google)  cmd_google ;;
    check)   cmd_check ;;
    *)       sed -n '2,9p' "$0"; exit 1 ;;
esac
