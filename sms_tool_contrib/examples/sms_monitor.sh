#!/bin/sh
# sms_monitor.sh - example: forward received SMS to an HTTP webhook
#
# This is an EXAMPLE showing how to build a monitoring/forwarding service on
# top of sms_tool. It is not part of the core tool and has no build dependency.
#
# Design notes:
#   * Uses `sms_tool -j recv` (JSON output) instead of parsing human-readable
#     text, so field boundaries are unambiguous and content is already
#     JSON-escaped by sms_tool itself.
#   * Triggers on "storage has messages" (status used > 0), not on count
#     changes: a failed delivery keeps the message and is retried next poll.
#   * Concatenated SMS are merged by (sender, reference) before delivery.
#   * A mkdir-based lock prevents two instances from fighting over the tty.
#   * All credentials/endpoints live in the config file, never in this script.
#
# Requires: sms_tool (with -j), curl, awk, sed, grep, date, logger, mkdir
#
# Usage:
#   cp examples/sms_monitor.conf.example /etc/sms_monitor.conf
#   # edit the config, then:
#   sh examples/sms_monitor.sh
#
# The delivery is split into two independent, optional sinks:
#   1) webhook  - a generic HTTP POST with a JSON body (works with Feishu
#                 bot, DingTalk, Telegram, Gotify, or any custom endpoint).
#   2) bitable  - optional Feishu Sheets append, disabled by default.

set -u

CONF_FILE="${SMS_MONITOR_CONF:-/etc/sms_monitor.conf}"

if [ ! -r "$CONF_FILE" ]; then
    echo "sms_monitor: cannot read config: $CONF_FILE" >&2
    echo "copy examples/sms_monitor.conf.example and edit it" >&2
    exit 1
fi
. "$CONF_FILE"

# Defaults, may be overridden by the config file.
: "${SMS_TOOL:=sms_tool}"
: "${DEVICE:=/dev/ttyUSB0}"
: "${POLL_INTERVAL:=5}"
: "${TMP_DIR:=/tmp/sms_monitor}"
: "${LOCK_DIR:=/tmp/sms_monitor.lock}"
: "${WEBHOOK_URL:=}"
: "${WEBHOOK_BODY_TEMPLATE:=""}"
: "${BITABLE_ENABLE:=0}"

log() {
    _msg="[$(date '+%Y-%m-%d %H:%M:%S')] $*"
    echo "$_msg"
    logger -t sms_monitor "$_msg" 2>/dev/null || true
}

# -- single instance lock -----------------------------------------------------
acquire_lock() {
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo $$ > "$LOCK_DIR/pid"
        return 0
    fi
    _pid=$(cat "$LOCK_DIR/pid" 2>/dev/null)
    if [ -n "${_pid:-}" ] && kill -0 "$_pid" 2>/dev/null; then
        return 1
    fi
    rm -rf "$LOCK_DIR"
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo $$ > "$LOCK_DIR/pid"
        return 0
    fi
    return 1
}

# Register cleanup only AFTER we own the lock. Otherwise a losing instance
# would delete the winner's lock on exit.
acquire_lock || { log "another instance is running, exiting"; exit 0; }
trap 'rm -rf "$LOCK_DIR"' EXIT INT TERM

# -- JSON helpers -------------------------------------------------------------
# Escape a plain shell string for embedding in a JSON string literal.
json_escape() {
    printf '%s' "$1" | tr -d '\r' \
        | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' \
        | awk 'NR>1{printf "\\n"} {printf "%s", $0}'
}

# Pass through content that sms_tool already JSON-escaped in its -j output.
# Only real newlines (which cannot appear in the JSON itself) are converted,
# so existing \\n / \\uXXXX / \\" sequences stay exactly as sms_tool wrote them.
json_preescaped() {
    printf '%s' "$1" | tr -d '\r' \
        | awk 'NR>1{printf "\\n"} {printf "%s", $0}'
}

# Extract one JSON field from `sms_tool -j recv` output. The content field is
# already escaped by sms_tool, so we pass it through untouched.
# $1 = json line, $2 = key. Prints the raw (still-escaped) value.
json_get() {
    # Data is passed via the environment, not `awk -v`, because awk -v
    # interprets backslash escapes (\u, \n, \\) and would corrupt the raw
    # JSON-escaped content. BEGIN means awk never reads stdin (important: this
    # is called inside a `while read ... < objects` loop).
    JG_S="$1" JG_KEY="$2" awk 'BEGIN {
        s = ENVIRON["JG_S"]
        key = ENVIRON["JG_KEY"]
        pat = "\"" key "\":"
        p = index(s, pat)
        if (p == 0) exit
        v = substr(s, p + length(pat))
        if (substr(v, 1, 1) == "\"") {
            v = substr(v, 2)
            out = ""
            i = 1
            while (i <= length(v)) {
                c = substr(v, i, 1)
                if (c == "\\") {
                    out = out c
                    i++
                    if (i <= length(v)) { out = out substr(v, i, 1); i++ }
                    continue
                }
                if (c == "\"") break
                out = out c
                i++
            }
            print out
        } else {
            sub(/,.*/, "", v)
            sub(/}.*/, "", v)
            print v
        }
    }'
}

# -- modem helpers ------------------------------------------------------------
sms_used() {
    _out=$("$SMS_TOOL" -d "$DEVICE" status 2>/dev/null) || return 1
    [ -n "$_out" ] || return 1
    printf '%s' "$_out" | awk -F'used: ' '{print $2}' | cut -d',' -f1 | tr -d ' \n'
}

# -- delivery -----------------------------------------------------------------
render_webhook_body() {
    # $1 sender  $2 timestamp  $3 body  $4 indexes
    _from=$(json_escape "$1")
    _dt=$(json_escape "$2")
    _body=$(json_preescaped "$3")
    _idx=$(json_escape "$4")
    _text="New SMS\\nFrom: ${_from}\\nTime: ${_dt}\\nBody: ${_body}"

    if [ -n "$WEBHOOK_BODY_TEMPLATE" ]; then
        # Template may use {{text}}, {{from}}, {{time}}, {{body}}, {{indexes}}.
        # Values are already JSON-escaped, so direct substitution is safe.
        printf '%s' "$WEBHOOK_BODY_TEMPLATE" \
            | sed -e "s|{{text}}|${_text}|g" \
                  -e "s|{{from}}|${_from}|g" \
                  -e "s|{{time}}|${_dt}|g" \
                  -e "s|{{body}}|${_body}|g" \
                  -e "s|{{indexes}}|${_idx}|g"
    else
        printf '{"msg_type":"text","content":{"text":"%s"}}' "$_text"
    fi
}

post_webhook() {
    [ -n "$WEBHOOK_URL" ] || return 0
    _body=$1
    _resp=$(curl -s --max-time 15 -X POST "$WEBHOOK_URL" \
        -H 'Content-Type: application/json' -d "$_body") || return 1
    # Feishu/DingTalk return code 0 on success. Generic 2xx endpoints that do
    # not return a JSON code are treated as success.
    _code=$(printf '%s' "$_resp" | awk -F'"code":' '{print $2}' | cut -d',' -f1 | tr -d ' }')
    if [ -n "$_code" ] && [ "$_code" != "0" ]; then
        log "webhook rejected delivery: $_resp"
        return 1
    fi
    return 0
}

feishu_token() {
    _resp=$(curl -s --max-time 10 -X POST \
        'https://open.feishu.cn/open-apis/auth/v3/tenant_access_token/internal' \
        -H 'Content-Type: application/json' \
        -d "{\"app_id\":\"${FS_APP_ID}\",\"app_secret\":\"${FS_APP_SECRET}\"}") || return 1
    printf '%s' "$_resp" | awk -F'"tenant_access_token":"' '{print $2}' | cut -d'"' -f1
}

bitable_append() {
    [ "$BITABLE_ENABLE" = "1" ] || return 0
    _token=$1; _from=$2; _dt=$3; _body=$4; _idx=$5
    _payload=$(cat <<EOF
{"valueRange":{"range":"${FS_TABLE_ID}!A:D","values":[["${_dt}","${_from}","${_body}","${_idx}"]]}}
EOF
)
    _resp=$(curl -s --max-time 15 -X POST \
        "https://open.feishu.cn/open-apis/sheets/v2/spreadsheets/${FS_APP_TOKEN}/values_append" \
        -H "Authorization: Bearer ${_token}" \
        -H 'Content-Type: application/json' -d "$_payload") || return 1
    _code=$(printf '%s' "$_resp" | awk -F'"code":' '{print $2}' | cut -d',' -f1 | tr -d ' }')
    [ "$_code" = "0" ] || { log "bitable append failed: $_resp"; return 1; }
    return 0
}

# -- main processing ----------------------------------------------------------
process_all() {
    _raw=$("$SMS_TOOL" -j -d "$DEVICE" recv 2>/dev/null) || return 1
    [ -n "$_raw" ] || return 0
    case "$_raw" in
        *'"msg":[]'*) return 0 ;;
    esac

    rm -rf "$TMP_DIR" && mkdir -p "$TMP_DIR" || return 1
    _grp="$TMP_DIR/grp"; mkdir -p "$_grp"

    # Split the JSON array into one object per line. sms_tool emits a flat
    # object per message; content is escaped, so a literal "}\n"-free split
    # on "},{" is safe for this specific output format.
    # Ensure a trailing newline so `while read` processes the last object too.
    printf '%s\n' "$_raw" \
        | sed 's/^.*"msg":\[//; s/\]}$//' \
        | sed 's/},{/}\n{/g' > "$TMP_DIR/objects"

    _bitable_token=""
    if [ "$BITABLE_ENABLE" = "1" ]; then
        _bitable_token=$(feishu_token)
        [ -n "$_bitable_token" ] || log "feishu token failed, bitable disabled this round"
    fi

    while IFS= read -r _obj; do
        [ -n "$_obj" ] || continue
        _idx=$(json_get "$_obj" index)
        _from=$(json_get "$_obj" sender)
        _dt=$(json_get "$_obj" timestamp)
        _ref=$(json_get "$_obj" reference)
        _part=$(json_get "$_obj" part)
        _total=$(json_get "$_obj" total)
        _body=$(json_get "$_obj" content)
        [ -n "$_idx" ] || continue

        if [ -z "$_ref" ]; then
            log "single SMS #${_idx} from=${_from}"
            _wb=$(render_webhook_body "$_from" "$_dt" "$_body" "$_idx")
            if post_webhook "$_wb"; then
                [ "$BITABLE_ENABLE" = "1" ] && [ -n "$_bitable_token" ] \
                    && bitable_append "$_bitable_token" "$(json_escape "$_from")" \
                        "$(json_escape "$_dt")" "$(json_preescaped "$_body")" "$(json_escape "$_idx")"
                "$SMS_TOOL" -d "$DEVICE" delete "$_idx" 2>/dev/null
                log "SMS #${_idx} deleted"
            fi
            continue
        fi

        # Concatenated SMS: stage each part, merge when all parts are present.
        _key="${_from}_${_ref}"
        printf '%s' "$_body" > "$_grp/${_key}_seg${_part}.txt"
        _info="$_grp/${_key}.info"
        if [ ! -f "$_info" ]; then
            printf 'FROM=%s\nDT=%s\nTOTAL=%s\nIDXS=%s\n' \
                "$_from" "$_dt" "$_total" "$_idx" > "$_info"
        else
            # Append index without duplicates: all parts of one ref share the
            # same info file, so accumulate their indexes here.
            _cur=$(grep '^IDXS=' "$_info" | cut -d= -f2)
            case ",${_cur}," in
                *",${_idx},"*) ;;
                *) sed -i "s/^IDXS=.*/IDXS=${_cur},${_idx}/" "$_info" ;;
            esac
        fi
    done < "$TMP_DIR/objects"

    for _info in "$_grp"/*.info; do
        [ -f "$_info" ] || continue
        _from=$(grep '^FROM=' "$_info" | cut -d= -f2)
        _dt=$(grep '^DT=' "$_info" | cut -d= -f2)
        _total=$(grep '^TOTAL=' "$_info" | cut -d= -f2)
        _idxs=$(grep '^IDXS=' "$_info" | cut -d= -f2)
        _base=$(basename "$_info" .info)

        case "$_total" in ''|*[!0-9]*) log "bad TOTAL in $_info: $_total"; continue ;; esac

        _i=1; _complete=1; _full=""
        while [ "$_i" -le "$_total" ]; do
            _sf="$_grp/${_base}_seg${_i}.txt"
            if [ ! -f "$_sf" ]; then _complete=0; break; fi
            _full="${_full}$(cat "$_sf")"
            _i=$((_i + 1))
        done
        if [ "$_complete" = "0" ]; then
            log "group ${_base} incomplete (${_total} parts), keeping for next poll"
            continue
        fi

        log "merged SMS ${_base} parts=${_total} from=${_from}"
        _wb=$(render_webhook_body "$_from" "$_dt" "$_full" "$_idxs")
        if post_webhook "$_wb"; then
            if [ "$BITABLE_ENABLE" = "1" ] && [ -n "$_bitable_token" ]; then
                bitable_append "$_bitable_token" "$(json_escape "$_from")" \
                    "$(json_escape "$_dt")" "$(json_preescaped "$_full")" "$(json_escape "$_idxs")"
            fi
            for _d in $(printf '%s' "$_idxs" | tr ',' ' '); do
                "$SMS_TOOL" -d "$DEVICE" delete "$_d" 2>/dev/null
                log "SMS #${_d} deleted"
            done
        fi
    done
}

# -- main loop ----------------------------------------------------------------
log "sms_monitor started: device=${DEVICE} interval=${POLL_INTERVAL}s"

while true; do
    _used=$(sms_used)
    if [ -z "$_used" ]; then
        log "modem not ready"
        sleep "$POLL_INTERVAL"
        continue
    fi
    case "$_used" in
        ''|*[!0-9]*) log "bad status value: $_used"; sleep "$POLL_INTERVAL"; continue ;;
    esac

    if [ "$_used" -gt 0 ]; then
        process_all
    fi
    sleep "$POLL_INTERVAL"
done
