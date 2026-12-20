#!/bin/sh
# sms_monitor.sh - OpenWrt SMS Monitor → 飞书表格 + 机器人
# 依赖: sms_tool, curl, awk, grep, sed
#
# 处理模型:
#   modem 中只要还有短信(used>0)就收取并处理；成功的删除，失败/缺段的保留，
#   下一轮自动重试。不依赖"短信数量变化"，避免漏处理与失败不重试。
#   通过 mkdir 锁保证单实例，避免多个进程争抢串口。
#   凭证存放于 /etc/sms_monitor.conf (600)，不写入脚本。

DEVICE="/dev/ttyUSB2"
POLL_INTERVAL=5
TMP_DIR="/tmp/sms_proc"
LOCK_DIR="/tmp/sms_monitor.lock"
CONF_FILE="/etc/sms_monitor.conf"

[ -r "$CONF_FILE" ] || { echo "无法读取配置: $CONF_FILE" >&2; exit 1; }
. "$CONF_FILE"
: "${FS_APP_ID:?配置缺少 FS_APP_ID}"
: "${FS_APP_SECRET:?配置缺少 FS_APP_SECRET}"
: "${FS_APP_TOKEN:?配置缺少 FS_APP_TOKEN}"
: "${FS_TABLE_ID:?配置缺少 FS_TABLE_ID}"
: "${FS_WEBHOOK:?配置缺少 FS_WEBHOOK}"

log() {
    local msg="[$(date '+%Y-%m-%d %H:%M:%S')] $*"
    echo "$msg"
    logger -t sms_monitor "$msg" 2>/dev/null || true
}

# ── 单实例锁（mkdir 原子操作，兼容 BusyBox） ──────────────────────────────
acquire_lock() {
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo $$ > "$LOCK_DIR/pid"
        return 0
    fi
    local pid
    pid=$(cat "$LOCK_DIR/pid" 2>/dev/null)
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        return 1
    fi
    # 持有者已死，清理残留锁
    rm -rf "$LOCK_DIR"
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo $$ > "$LOCK_DIR/pid"
        return 0
    fi
    return 1
}

# 注意：trap 必须在抢锁成功之后设置，否则抢锁失败的实例退出时会误删持有者的锁
acquire_lock || { log "已有实例在运行，退出"; exit 0; }
trap 'rm -rf "$LOCK_DIR"' EXIT INT TERM

# ── JSON 转义：反斜杠、双引号、真实换行 → \n 字面量 ───────────────────────
json_escape() {
    printf '%s' "$1" | tr -d '\r' \
        | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' \
        | awk 'NR>1{printf "\\n"} {printf "%s", $0}'
}

# ── 获取飞书 tenant_access_token ───────────────────────────────────────────
get_feishu_token() {
    local resp
    resp=$(curl -s --max-time 10 -X POST \
        "https://open.feishu.cn/open-apis/auth/v3/tenant_access_token/internal" \
        -H "Content-Type: application/json" \
        -d "{\"app_id\":\"${FS_APP_ID}\",\"app_secret\":\"${FS_APP_SECRET}\"}") || return 1
    echo "$resp" | awk -F'"tenant_access_token":"' '{print $2}' | cut -d'"' -f1
}

# ── 写入飞书表格一行 ──────────────────────────────────────────────────────
save_to_bitable() {
    local token="$1" from="$2" dt="$3" body="$4" indexes="$5"
    local from_e dt_e body_e idx_e
    from_e=$(json_escape "$from")
    dt_e=$(json_escape "$dt")
    body_e=$(json_escape "$body")
    idx_e=$(json_escape "$indexes")

    local payload
    payload=$(cat <<EOF
{
    "valueRange": {
        "range": "${FS_TABLE_ID}!A:D",
        "values": [["${dt_e}", "${from_e}", "${body_e}", "${idx_e}"]]
    }
}
EOF
)
    local resp code
    resp=$(curl -s --max-time 15 -X POST \
        "https://open.feishu.cn/open-apis/sheets/v2/spreadsheets/${FS_APP_TOKEN}/values_append" \
        -H "Authorization: Bearer ${token}" \
        -H "Content-Type: application/json" \
        -d "$payload") || return 1
    code=$(echo "$resp" | awk -F'"code":' '{print $2}' | cut -d',' -f1 | tr -d ' ')
    if [ "$code" = "0" ]; then
        return 0
    fi
    log "写表格失败: resp=${resp}"
    return 1
}

# ── 推送飞书机器人 ────────────────────────────────────────────────────────
send_to_bot() {
    local from="$1" dt="$2" body="$3"
    local text text_e resp code
    text=$(printf '📩 新短信\n发件人: %s\n时间: %s\n内容: %s' "$from" "$dt" "$body")
    text_e=$(json_escape "$text")
    resp=$(curl -s --max-time 15 -X POST "$FS_WEBHOOK" \
        -H "Content-Type: application/json" \
        -d "{\"msg_type\":\"text\",\"content\":{\"text\":\"${text_e}\"}}") || return 1
    code=$(echo "$resp" | awk -F'"code":' '{print $2}' | cut -d',' -f1 | tr -d ' ')
    if [ "$code" = "0" ]; then
        return 0
    fi
    log "推送飞书机器人失败: resp=${resp}"
    return 1
}

# ── 获取 modem 中短信占用数 ───────────────────────────────────────────────
get_sms_used() {
    local out
    out=$(sms_tool -d "$DEVICE" status 2>/dev/null) || return 1
    [ -n "$out" ] || return 1
    echo "$out" | awk -F'used: ' '{print $2}' | cut -d',' -f1 | tr -d ' \n'
}

# ── 解析 recv 输出，每条短信写到 $TMP_DIR/<index>.sms ─────────────────────
parse_recv_output() {
    local raw="$1"
    echo "$raw" | awk '
    /^MSG: [0-9]+/ {
        if (idx != "") { print body > (dir "/" idx ".sms") }
        idx = $2
        body = ""
        next
    }
    /^No response from modem/ { next }
    {
        body = body $0 "\n"
    }
    END {
        if (idx != "") { print body > (dir "/" idx ".sms") }
    }
    ' dir="$TMP_DIR"
}

# ── 从单条 .sms 文件提取字段 ──────────────────────────────────────────────
field() { grep "^${1}: " "$2" | head -1 | sed "s/^${1}: //"; }

# ── 处理单条短信或写入分段分组 ────────────────────────────────────────────
process_one() {
    local token="$1" f="$2" grp_dir="$3"
    local idx from dt ref_no seg_cur seg_tot body_lines

    idx=$(basename "$f" .sms)
    from=$(field "From" "$f")
    dt=$(field "Date/Time" "$f")
    ref_no=$(grep "^Reference number:" "$f" | head -1 | awk '{print $3}')
    seg_cur=$(grep "^SMS segment" "$f" | head -1 | awk '{print $3}')
    seg_tot=$(grep "^SMS segment" "$f" | head -1 | awk '{print $5}')
    body_lines=$(awk '/^From: |^Date\/Time: |^Reference number: |^SMS segment /{next} {print}' "$f" | sed '/^$/d')

    if [ -z "$ref_no" ]; then
        log "处理单条短信 #${idx} from=${from}"
        if save_to_bitable "$token" "$from" "$dt" "$body_lines" "$idx"; then
            send_to_bot "$from" "$dt" "$body_lines"
            sms_tool -d "$DEVICE" delete "$idx" 2>/dev/null
            log "短信 #${idx} 已删除"
        fi
        return 0
    fi

    # 分段短信：本轮先落盘，同轮内由 process_group 合并
    case "${seg_cur}${seg_tot}" in
        ''|*[!0-9]*) log "短信 #${idx} 分段信息异常，跳过"; return 1 ;;
    esac
    local grp_key="${from}_${ref_no}"
    local grp_file="${grp_dir}/${grp_key}.info"
    local seg_file="${grp_dir}/${grp_key}_seg${seg_cur}.txt"

    printf '%s' "$body_lines" > "$seg_file"
    if [ ! -f "$grp_file" ]; then
        printf 'FROM=%s\nDT=%s\nTOTAL=%s\nIDXS=%s\n' \
            "$from" "$dt" "$seg_tot" "$idx" > "$grp_file"
    else
        local cur_idxs
        cur_idxs=$(grep "^IDXS=" "$grp_file" | cut -d= -f2)
        case ",${cur_idxs}," in
            *",${idx},"*) ;;
            *) sed -i "s/^IDXS=.*/IDXS=${cur_idxs},${idx}/" "$grp_file" ;;
        esac
    fi
}

# ── 处理一个分段分组（段齐则合并上传并删除，缺段则保留等下轮） ────────────
process_group() {
    local token="$1" info="$2" grp_dir="$3"
    local grp_from grp_dt grp_total grp_idxs base
    grp_from=$(grep "^FROM=" "$info" | cut -d= -f2)
    grp_dt=$(grep "^DT=" "$info" | cut -d= -f2)
    grp_total=$(grep "^TOTAL=" "$info" | cut -d= -f2)
    grp_idxs=$(grep "^IDXS=" "$info" | cut -d= -f2)
    base=$(basename "$info" .info)

    case "$grp_total" in
        ''|*[!0-9]*) log "分组 ${base} 的 TOTAL 异常: ${grp_total}"; return 1 ;;
    esac

    local i=1 complete=1 full_body="" sf part
    while [ "$i" -le "$grp_total" ]; do
        sf="${grp_dir}/${base}_seg${i}.txt"
        if [ ! -f "$sf" ]; then
            complete=0
            break
        fi
        part=$(cat "$sf")
        full_body="${full_body}${part}"
        i=$((i+1))
    done

    if [ "$complete" = "0" ]; then
        log "分组 ${base} 分段未到齐 (共${grp_total}段)，短信保留，等待下轮"
        return 0
    fi

    log "处理合并短信 refs=${base} segs=${grp_total} from=${grp_from}"
    if save_to_bitable "$token" "$grp_from" "$grp_dt" "$full_body" "$grp_idxs"; then
        send_to_bot "$grp_from" "$grp_dt" "$full_body"
        local idx_del
        for idx_del in $(echo "$grp_idxs" | tr ',' ' '); do
            sms_tool -d "$DEVICE" delete "$idx_del" 2>/dev/null
            log "短信 #${idx_del} 已删除"
        done
    fi
}

# ── 收取并处理当前所有短信 ────────────────────────────────────────────────
process_all() {
    local token="$1"
    local raw
    raw=$(sms_tool -d "$DEVICE" recv 2>/dev/null) || return 1
    [ -n "$raw" ] || return 0

    rm -rf "$TMP_DIR" && mkdir -p "$TMP_DIR"
    parse_recv_output "$raw"

    local grp_dir="${TMP_DIR}/grp"
    mkdir -p "$grp_dir"

    local f info
    for f in "$TMP_DIR"/*.sms; do
        [ -f "$f" ] || continue
        process_one "$token" "$f" "$grp_dir"
    done
    for info in "${grp_dir}"/*.info; do
        [ -f "$info" ] || continue
        process_group "$token" "$info" "$grp_dir"
    done
}

# ── 主循环 ────────────────────────────────────────────────────────────────
log "=== SMS Monitor 启动，设备: ${DEVICE}，间隔: ${POLL_INTERVAL}s ==="

while true; do
    used=$(get_sms_used)
    if [ -z "$used" ]; then
        log "无法获取短信状态（modem 未就绪？）"
        sleep "$POLL_INTERVAL"
        continue
    fi
    case "$used" in
        ''|*[!0-9]*) log "短信状态解析异常: ${used}"; sleep "$POLL_INTERVAL"; continue ;;
    esac

    if [ "$used" -gt 0 ]; then
        token=$(get_feishu_token)
        if [ -z "$token" ]; then
            log "获取飞书 Token 失败，跳过本轮"
        else
            process_all "$token"
        fi
    fi

    sleep "$POLL_INTERVAL"
done
