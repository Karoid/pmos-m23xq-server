#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# m23xq-lte - Cellular LTE/5G data & SMS helper via ModemManager + QMI/rmnet_ipa0
# Privacy warning: 'status' output includes your device IMEI and carrier info.
# Always redact IMEI/phone numbers before sharing logs on public forums.
set -eu

APN_DEFAULT="${LTE_APN:-internet}"

find_modem() {
    mmcli -L 2>/dev/null | sed -n 's|.*/Modem/\([0-9]*\).*|\1|p' | head -n1
}

cmd="${1:-status}"
MODEM="$(find_modem || true)"
if [ -z "$MODEM" ]; then
    echo "ERROR: No modem found in ModemManager (check: rc-service modemmanager status)" >&2
    exit 1
fi

case "$cmd" in
    status)
        mmcli -m "$MODEM"
        echo "=== SMS ==="
        mmcli -m "$MODEM" --messaging-list-sms 2>/dev/null || true
        ;;
    up)
        APN="${2:-$APN_DEFAULT}"
        CR=$(printf '\r')
        case "$APN" in
            ""|*,*|*"'"*|*\"*|*\\*|*" "*|*"	"*|*"
"*|*"$CR"*)
                echo "ERROR: Invalid APN name: '$APN'" >&2
                exit 1
                ;;
        esac
        echo "Enabling modem $MODEM and connecting APN=$APN..."
        ip link set rmnet_ipa0 up 2>/dev/null || true
        mmcli -m "$MODEM" -e || true
        mmcli -m "$MODEM" --simple-connect="apn=${APN},ip-type=ipv4v6"
        BEARERS=$(mmcli -m "$MODEM" -K 2>/dev/null | sed -n 's|^modem\.generic\.bearers\.value\[[0-9]*\][[:space:]]*:[[:space:]]*.*/Bearer/\([0-9]*\).*|\1|p')
        if [ -z "$BEARERS" ]; then
            BEARERS=$(mmcli -m "$MODEM" | awk '/Bearer[[:space:]]*\|/,0' | sed -n 's|.*/Bearer/\([0-9]*\).*|\1|p')
        fi
        if [ -z "$BEARERS" ]; then
            BEARERS=$(mmcli -m "$MODEM" | sed -n 's|.*/Bearer/\([0-9]*\).*|\1|p')
        fi
        if [ -z "$BEARERS" ]; then
            echo "ERROR: No active bearer found" >&2
            exit 1
        fi
        BINFO=""
        IFACE=""
        IP4=""
        PREFIX4=""
        GW4=""
        MTU=""
        DNS1=""
        for b in $BEARERS; do
            cand_info=$(mmcli -b "$b" 2>/dev/null || true)
            cand_iface=$(printf '%s\n' "$cand_info" | awk -F': ' '/interface:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2; exit}')
            cand_ip4=$(printf '%s\n' "$cand_info" | awk -F': ' '/address:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); if ($2 ~ /^[0-9]+\./) {print $2; exit}}')
            if [ -n "$cand_iface" ] && [ -n "$cand_ip4" ]; then
                BINFO="$cand_info"
                IFACE="$cand_iface"
                IP4="$cand_ip4"
                PREFIX4=$(printf '%s\n' "$cand_info" | awk -F': ' '/prefix:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); if ($2 ~ /^[0-9]+$/ && $2 <= 32) {print $2; exit}}')
                GW4=$(printf '%s\n' "$cand_info" | awk -F': ' '/gateway:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); if ($2 ~ /^[0-9]+\./) {print $2; exit}}')
                MTU=$(printf '%s\n' "$cand_info" | awk -F': ' '/mtu:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2; exit}')
                DNS1=$(printf '%s\n' "$cand_info" | awk -F': ' '/dns:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); split($2,a,","); for (i in a) { gsub(/ /,"",a[i]); if (a[i] ~ /^[0-9]+\./) { print a[i]; exit } }}')
                break
            fi
        done
        if [ -z "$IFACE" ] || [ -z "$IP4" ]; then
            echo "ERROR: No bearer with an IPv4 interface/address found (checked bearers: $BEARERS)" >&2
            exit 1
        fi
        printf '%s\n' "$BINFO"
        ip link set "$IFACE" up
        [ -n "$MTU" ] && ip link set "$IFACE" mtu "$MTU" 2>/dev/null || true
        ip -4 addr flush dev "$IFACE" 2>/dev/null || true
        ip -4 addr add "${IP4}/${PREFIX4:-30}" dev "$IFACE"
        # Use metric 4000 (above dhcpcd Wi-Fi ~3000) so Wi-Fi stays preferred when both are up
        if [ -n "$GW4" ]; then
            ip -4 route replace default via "$GW4" dev "$IFACE" metric 4000
        else
            ip -4 route replace default dev "$IFACE" metric 4000
        fi
        if [ -n "$DNS1" ] && ! grep -Fqx "nameserver $DNS1" /etc/resolv.conf 2>/dev/null; then
            echo "nameserver $DNS1" >> /etc/resolv.conf
        fi
        echo "LTE DATA UP: iface=$IFACE ip=${IP4}/${PREFIX4:-30} gw=${GW4:-dev} dns=${DNS1:-none} metric=4000"
        ;;
    down)
        ACTIVE_IFACES=""
        for b in $(mmcli -m "$MODEM" 2>/dev/null | sed -n 's|.*/Bearer/\([0-9]*\).*|\1|p'); do
            bi=$(mmcli -b "$b" 2>/dev/null | awk -F': ' '/interface:/{gsub(/^[ \t]+|[ \t]+$/,"",$2); print $2; exit}')
            [ -n "$bi" ] && ACTIVE_IFACES="$ACTIVE_IFACES $bi"
        done
        mmcli -m "$MODEM" --simple-disconnect || true
        for iface in $ACTIVE_IFACES rmnet_ipa0 /sys/class/net/rmnet_data* /sys/class/net/qmapmux*; do
            iface=$(basename "$iface")
            ip link show "$iface" >/dev/null 2>&1 || continue
            ip -4 route del default dev "$iface" metric 4000 2>/dev/null || true
            ip -4 addr flush dev "$iface" 2>/dev/null || true
        done
        echo "LTE data disconnected."
        ;;
    sms-list)
        mmcli -m "$MODEM" --messaging-list-sms
        ;;
    sms-read)
        ID="${2:?Usage: m23xq-lte sms-read <id>}"
        mmcli -m "$MODEM" -s "$ID"
        ;;
    sms-send)
        NUM="${2:?Usage: m23xq-lte sms-send <number> <text>}"
        TXT="${3:?Usage: m23xq-lte sms-send <number> <text>}"
        NUM_DIGITS="${NUM#+}"
        case "$NUM_DIGITS" in
            ""|*[!0-9]*)
                echo "ERROR: Invalid recipient number (optional leading '+' followed by digits only)." >&2
                exit 1
                ;;
        esac
        CR=$(printf '\r')
        case "$TXT" in
            *"'"*|*\\*|*"
"*|*"$CR"*)
                echo "ERROR: SMS text cannot contain single quotes, backslashes, or newlines." >&2
                exit 1
                ;;
        esac
        SMS_OUT=$(mmcli -m "$MODEM" --messaging-create-sms="text='${TXT}',number='${NUM}'")
        SMS_PATH=$(printf '%s\n' "$SMS_OUT" | sed -n 's|.*/SMS/\([0-9]*\).*|\1|p' | head -n1)
        if [ -z "$SMS_PATH" ]; then
            echo "ERROR: Failed to parse created SMS id from mmcli output: $SMS_OUT" >&2
            exit 1
        fi
        mmcli -m "$MODEM" -s "$SMS_PATH" --send
        echo "SMS sent (id=$SMS_PATH)."
        ;;
    *)
        echo "Usage: $0 {status|up [apn]|down|sms-list|sms-read <id>|sms-send <num> <text>}"
        exit 1
        ;;
esac
