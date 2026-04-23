#!/usr/bin/env bash
# =============================================================================
# tigeralert.sh — UDP Alert Sender for tigerfile
# =============================================================================
#
# Called by tigerfile whenever a monitored file system event occurs.
# All alert data is received via environment variables set by tigerfile.
#
# ENVIRONMENT VARIABLES (set by tigerfile before invoking this script):
#
#   TIGER_TIMESTAMP   — Event timestamp          e.g. "2026-04-23 14:02:11"
#   TIGER_EVENT       — Event type               e.g. "MODIFY", "DELETE"
#   TIGER_TYPE        — Target type              e.g. "[FILE]" or "[DIR] "
#   TIGER_PATH        — Full path of the target  e.g. "/etc/passwd"
#   TIGER_HOST        — Hostname of this machine
#   TIGER_PID         — PID of the tigerfile process
#
# UDP DESTINATION (read from this script's own config or overridden via env):
#
#   TIGER_ALERT_HOST  — UDP destination host     (default: 127.0.0.1)
#   TIGER_ALERT_PORT  — UDP destination port     (default: 5140)
#
# ALERT FORMAT:
#   A single UTF-8 line is sent as one UDP datagram:
#   TIGERFILE|<timestamp>|<event>|<type>|<path>|<hostname>|<pid>
#
# USAGE:
#   This script is not normally called directly.  Configure the path in
#   tigerfile.conf:
#       alert_script = /path/to/tigeralert.sh
#
#   To test manually:
#       TIGER_TIMESTAMP="2026-04-23 14:00:00" \
#       TIGER_EVENT="MODIFY" \
#       TIGER_TYPE="[FILE]" \
#       TIGER_PATH="/etc/passwd" \
#       TIGER_HOST="myserver" \
#       TIGER_PID="12345" \
#       TIGER_ALERT_HOST="192.168.1.100" \
#       TIGER_ALERT_PORT="5140" \
#       ./tigeralert.sh
#
# =============================================================================

set -euo pipefail

# ── Defaults ──────────────────────────────────────────────────────────────────

: "${TIGER_ALERT_HOST:=127.0.0.1}"
: "${TIGER_ALERT_PORT:=5140}"

# ── Validate required variables ───────────────────────────────────────────────

missingVars=()
for requiredVar in TIGER_TIMESTAMP TIGER_EVENT TIGER_TYPE TIGER_PATH TIGER_HOST TIGER_PID; do
    if [[ -z "${!requiredVar:-}" ]]; then
        missingVars+=("$requiredVar")
    fi
done

if [[ ${#missingVars[@]} -gt 0 ]]; then
    echo "tigeralert: missing required env vars: ${missingVars[*]}" >&2
    exit 1
fi

# ── Build the alert payload ───────────────────────────────────────────────────
#
# Format: TIGERFILE|timestamp|event|type|path|hostname|pid
# Fields are pipe-delimited; no newline is included in the datagram.

alertPayload="TIGERFILE|${TIGER_TIMESTAMP}|${TIGER_EVENT}|${TIGER_TYPE}|${TIGER_PATH}|${TIGER_HOST}|${TIGER_PID}"

# ── Send via UDP ──────────────────────────────────────────────────────────────
#
# /dev/udp/<host>/<port> is a bash built-in — no netcat or socat required.

sendUdpAlert() {
    local host="$1"
    local port="$2"
    local payload="$3"

    # Open a UDP socket via bash's built-in /dev/udp pseudo-device.
    # The subshell is used so the fd is closed automatically after the echo.
    (
        exec 9>/dev/udp/"${host}"/"${port}"
        printf '%s' "${payload}" >&9
    ) 2>/dev/null
}

# ── Retry logic (up to 3 attempts) ───────────────────────────────────────────

maxRetries=3
retryDelaySecs=1
sent=0

for attempt in $(seq 1 "${maxRetries}"); do
    if sendUdpAlert "${TIGER_ALERT_HOST}" "${TIGER_ALERT_PORT}" "${alertPayload}"; then
        sent=1
        break
    fi
    if [[ "${attempt}" -lt "${maxRetries}" ]]; then
        sleep "${retryDelaySecs}"
    fi
done

if [[ "${sent}" -eq 0 ]]; then
    echo "tigeralert: failed to send UDP alert after ${maxRetries} attempts" \
         "(host=${TIGER_ALERT_HOST} port=${TIGER_ALERT_PORT})" >&2
    exit 2
fi

exit 0
