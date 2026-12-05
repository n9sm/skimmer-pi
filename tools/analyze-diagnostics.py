#!/usr/bin/env python3
"""Summarise skimmer-soapy JSONL diagnostics (Python standard library only)."""
import argparse
import collections
import datetime as dt
import json
import sys


def band_of(freq_hz):
    mhz = freq_hz / 1e6
    bands = [
        (1.8, 2.0, "160m"), (3.5, 4.0, "80m"), (5.25, 5.45, "60m"),
        (7.0, 7.3, "40m"), (10.1, 10.15, "30m"), (14.0, 14.35, "20m"),
        (18.068, 18.168, "17m"), (21.0, 21.45, "15m"),
        (24.89, 24.99, "12m"), (28.0, 29.7, "10m"),
        (50.0, 54.0, "6m"),
    ]
    for lo, hi, name in bands:
        if lo <= mhz <= hi:
            return name
    return "other"


def parse_time(value):
    try:
        return dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except (AttributeError, ValueError):
        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("file", help="JSONL diagnostics file")
    ap.add_argument("--call", help="show every event for this callsign")
    ap.add_argument("--window", type=int, default=600,
                    help="cross-band duplicate window in seconds (default: 600)")
    args = ap.parse_args()

    events = []
    bad = 0
    with open(args.file, encoding="utf-8") as stream:
        for line_no, line in enumerate(stream, 1):
            try:
                item = json.loads(line)
                item["_time"] = parse_time(item.get("timestamp"))
                item["_line"] = line_no
                events.append(item)
            except (json.JSONDecodeError, TypeError):
                bad += 1

    candidates = [e for e in events if e.get("event") in
                  ("candidate_finalized", "decode_candidate")]
    discarded = [e for e in events if e.get("event") == "candidate_discarded"]
    rejected = [e for e in events if e.get("event") == "decode_rejected"]
    with_call = [e for e in candidates if e.get("callsign")]
    sent = [e for e in with_call if e.get("rbn_spot_sent")]
    reasons = collections.Counter(e.get("reason", "?") for e in with_call)
    calls = collections.Counter(e.get("callsign") for e in with_call)

    print(f"JSON records: {len(events)} (invalid lines: {bad})")
    print(f"Finalized callsign candidates: {len(candidates)}")
    print(f"Candidates discarded on retune/shutdown: {len(discarded)}")
    print(f"Ghost-rejected decode events: {len(rejected)}")
    print(f"Finalized candidates with callsign: {len(with_call)}")
    print(f"RBN/Telnet spots actually sent: {len(sent)}")
    confidences = [float(e["confidence"]) for e in with_call
                   if e.get("confidence") is not None]
    if confidences:
        print("Decoder confidence: "
              f"mean {sum(confidences)/len(confidences):.3f}, "
              f"min {min(confidences):.3f}, max {max(confidences):.3f}")
    print("\nRBN decision reasons:")
    for reason, count in reasons.most_common():
        print(f"  {reason:38s} {count:6d}")

    print("\nMost frequent callsign candidates:")
    for call, count in calls.most_common(20):
        print(f"  {call:12s} {count:6d}")

    # Same callsign seen on different bands within the requested time window.
    by_call = collections.defaultdict(list)
    for event in with_call:
        event["_band"] = band_of(float(event.get("rf_hz") or 0))
        if event.get("_time"):
            by_call[event["callsign"]].append(event)

    suspicious = []
    for call, rows in by_call.items():
        rows.sort(key=lambda e: e["_time"])
        for i, first in enumerate(rows):
            for second in rows[i + 1:]:
                delta = (second["_time"] - first["_time"]).total_seconds()
                if delta > args.window:
                    break
                if first["_band"] != second["_band"]:
                    suspicious.append((delta, call, first, second))

    print(f"\nCross-band repeat candidates within {args.window}s:")
    if not suspicious:
        print("  none")
    for delta, call, first, second in sorted(suspicious)[:100]:
        print(
            f"  {call:10s} {delta:6.1f}s  "
            f"{first['_band']} {first.get('rf_hz', 0)/1000:.1f} kHz "
            f"(SNR {first.get('snr_db', 0):.1f}, score {first.get('callsign_score', 0):.2f})"
            f" -> {second['_band']} {second.get('rf_hz', 0)/1000:.1f} kHz "
            f"(SNR {second.get('snr_db', 0):.1f}, score {second.get('callsign_score', 0):.2f})"
        )

    if args.call:
        rows = [e for e in events if e.get("callsign", "").upper() == args.call.upper()]
        print(f"\nAll diagnostic events for {args.call.upper()}:")
        if not rows:
            print("  no callsign candidate found")
        for e in rows:
            print(json.dumps({k: v for k, v in e.items() if not k.startswith("_")},
                             ensure_ascii=False, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        sys.exit(0)
