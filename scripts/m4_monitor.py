#!/usr/bin/env python3
"""
M4 Quantitative Experiment Monitor for UIT N06 Gateway.
Polls GET /api/v1/health periodically, logs CSV telemetry stats,
and optionally automates the 30-minute cloud outage Store-and-Forward test.

Usage:
  # Monitor 24h run (poll every 60s):
  python3 scripts/m4_monitor.py --url http://10.42.0.209:8080 --interval 60 --out logs/m4_24h.csv

  # Run automated 30-minute cloud-outage test (1800s offline + recovery check):
  python3 scripts/m4_monitor.py --url http://10.42.0.209:8080 --outage-sec 1800 --interval 10 --out logs/m4_outage_30m.csv
"""

import argparse
import csv
import json
import os
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone


def http_get_json(url, timeout=5):
    req = urllib.request.Request(url, method="GET")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def http_post_json(url, payload, timeout=5):
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url, data=data, headers={"Content-Type": "application/json"}, method="POST"
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def extract_row(health, phase):
    stor = health.get("storage", {})
    lat_e2e = health.get("latency", {}).get("end_to_end", {})
    lat_gw = health.get("latency", {}).get("gateway_processing", {})
    sub = health.get("mqtt_subscriber", {})
    nodes = health.get("nodes", [])
    node_summary = ";".join(
        f"{n.get('node_id')}:{n.get('sent')}/{n.get('received')}" for n in nodes
    )
    return {
        "utc_time": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "phase": phase,
        "uptime_s": health.get("uptime_seconds", ""),
        "board_temp_c": health.get("board_temp_c", ""),
        "cloud_online": health.get("cloud_online", ""),
        "emqx_connected": sub.get("connected", ""),
        "emqx_reconnects": sub.get("reconnects", ""),
        "total_records": stor.get("total_records", ""),
        "pending_records": stor.get("pending_records", ""),
        "sent_records": stor.get("sent_records", ""),
        "lifetime_received": stor.get("lifetime_received", ""),
        "lifetime_sent": stor.get("lifetime_sent", ""),
        "duplicates_ignored": stor.get("duplicates_ignored", ""),
        "delivery_rate_pct": round(float(stor.get("delivery_rate_pct", 0.0)), 3),
        "e2e_avg_ms": lat_e2e.get("avg_ms"),
        "e2e_max_ms": lat_e2e.get("max_ms"),
        "gw_avg_ms": lat_gw.get("avg_ms"),
        "gw_max_ms": lat_gw.get("max_ms"),
        "nodes": node_summary,
    }


def main():
    parser = argparse.ArgumentParser(description="M4 Experiment Monitor for UIT N06 Gateway")
    parser.add_argument("--url", default="http://127.0.0.1:8080", help="Gateway base URL")
    parser.add_argument("--interval", type=int, default=30, help="Polling interval in seconds")
    parser.add_argument("--duration-sec", type=int, default=0, help="Total monitor duration (0 = until Ctrl+C)")
    parser.add_argument("--outage-sec", type=int, default=0, help="If >0, toggle mock_online=false for this many seconds, then restore")
    parser.add_argument("--already-offline", action="store_true", help="Resume outage timer assuming cloud is already mock_online=false")
    parser.add_argument("--append", action="store_true", help="Append to existing CSV instead of overwriting")
    parser.add_argument("--out", default="logs/m4_monitor.csv", help="Output CSV path")
    args = parser.parse_args()

    base = args.url.rstrip("/")
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)

    fieldnames = [
        "utc_time", "phase", "uptime_s", "board_temp_c", "cloud_online", "emqx_connected", "emqx_reconnects",
        "total_records", "pending_records", "sent_records", "lifetime_received", "lifetime_sent",
        "duplicates_ignored", "delivery_rate_pct", "e2e_avg_ms", "e2e_max_ms",
        "gw_avg_ms", "gw_max_ms", "nodes"
    ]

    start = time.time()
    outage_started = args.already_offline and args.outage_sec > 0
    outage_t0 = start if outage_started else 0.0
    outage_ended = False

    print(f"[M4-MONITOR] Target: {base} | Interval: {args.interval}s | CSV: {args.out}")
    if args.outage_sec > 0:
        mode_note = "resuming already-offline" if outage_started else "auto offline -> restore"
        print(f"[M4-MONITOR] Outage test ({mode_note}): {args.outage_sec}s remaining -> restore")

    file_exists = os.path.exists(args.out) and os.path.getsize(args.out) > 0
    mode = "a" if (args.append and file_exists) else "w"
    with open(args.out, mode, newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        if mode == "w":
            writer.writeheader()

        try:
            while True:
                elapsed = time.time() - start
                phase = "monitor"

                if args.outage_sec > 0:
                    if not outage_started and elapsed >= args.interval:
                        print(f"[M4-MONITOR] Triggering cloud OFFLINE for {args.outage_sec}s...")
                        http_post_json(f"{base}/api/v1/control/cloud", {"mock_online": False})
                        outage_started = True
                        outage_t0 = time.time()
                    elif outage_started and not outage_ended and (time.time() - outage_t0) >= args.outage_sec:
                        print("[M4-MONITOR] Restoring cloud ONLINE (Store-and-Forward drain)...")
                        http_post_json(f"{base}/api/v1/control/cloud", {"mock_online": True})
                        outage_ended = True

                    if not outage_started:
                        phase = "baseline"
                    elif not outage_ended:
                        phase = "offline_30m"
                    else:
                        phase = "recovery"

                try:
                    health = http_get_json(f"{base}/api/v1/health")
                    row = extract_row(health, phase)
                    writer.writerow(row)
                    f.flush()
                    print(
                        f"[{row['utc_time']}] phase={phase} up={row['uptime_s']}s "
                        f"cloud={row['cloud_online']} emqx={row['emqx_connected']} "
                        f"rx={row['lifetime_received']} sent={row['lifetime_sent']} "
                        f"pend={row['pending_records']} rate={row['delivery_rate_pct']}% "
                        f"e2e_avg={row['e2e_avg_ms']}ms nodes=[{row['nodes']}]"
                    )
                except Exception as e:
                    print(f"[{datetime.now(timezone.utc).isoformat()}] ERROR polling health: {e}")

                if args.duration_sec > 0 and elapsed >= args.duration_sec:
                    print("[M4-MONITOR] Requested duration completed.")
                    break
                if args.outage_sec > 0 and outage_ended:
                    # Wait until pending drains to 0 (up to 120s)
                    if row.get("pending_records") == 0 and (time.time() - outage_t0) >= args.outage_sec + 15:
                        print("[M4-MONITOR] Outage recovery drained all PENDING records.")
                        break

                time.sleep(args.interval)
        except KeyboardInterrupt:
            print("\n[M4-MONITOR] Stopped by user.")


if __name__ == "__main__":
    main()
