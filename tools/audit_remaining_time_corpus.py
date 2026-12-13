#!/usr/bin/env python3
"""Host-only structural audit; never infer correlation or authentication from byte length."""
import argparse
from collections import Counter
import json
from pathlib import Path

from laberning_corpus import load_captures


def audit_capture(entry, doc):
    pending = {}
    seen_starts = set()
    rows = []
    for index, frame in enumerate(doc["frames"]):
        raw = bytes.fromhex(frame["hex"])
        if frame["crc"] == "present":
            raw = raw[:-2]
        if len(raw) < 9 or raw[0] & 0x20:
            continue
        offset = 2 if (raw[1] & 3) == 3 else 0
        if len(raw) < 9 + offset:
            continue
        dst = int.from_bytes(raw[2 + offset:5 + offset], "big")
        src = int.from_bytes(raw[5 + offset:8 + offset], "big")
        cmd = raw[8 + offset]
        data = raw[9 + offset:]
        if raw[0] & 0x40:
            # Even STARTs of unrelated commands or to a different peer end
            # this sender's pending exchange. Continuations do not.
            seen_starts.add(src)
            pending.pop(src, None)
            if cmd in (0x00, 0x03):
                pending[src] = (dst, cmd, data, index)
            continue

        request = pending.get(dst)
        if request and request[0] != src:
            request = None
        if request and raw[0] & 0x80:
            pending.pop(dst)
        if cmd != 0x04:
            continue
        if request and request[1:3] == (0x03, b"\x03\x00\x00"):
            context = "captured_main_info_request"
        elif request and request[1] == 0x00:
            context = "execute_ack_excluded"
        elif request:
            context = "other_private_variant_excluded"
        elif dst not in seen_starts and "/statuspoll/" in entry["upstream_path"]:
            context = "statuspoll_documented_request_omitted"
        else:
            context = "unknown_request_context"
        rows.append({
            "capture": entry["id"], "frame_index": index, "source_path": entry["local_path"],
            "request_context": context, "captured_request_index": request[3] if request else None,
            "payload_bytes": len(data), "layout_available": len(data) >= 8,
            "raw_candidate_6_7": int.from_bytes(data[6:8], "big") if len(data) >= 8 else None,
            "synthetic_or_reference": entry["classification"] == "synthetic_reference",
            "authentication": "unknown" if doc["key"] == "unknown" else "public_rekeyed_fixture_not_live_proof",
        })
    return rows


def audit():
    manifest, captures = load_captures()
    rows = [row for entry, doc in captures for row in audit_capture(entry, doc)]
    qualified = [
        row for row in rows
        if row["request_context"] in ("captured_main_info_request", "statuspoll_documented_request_omitted")
        and row["layout_available"] and not row["synthetic_or_reference"]
    ]
    high = [row for row in qualified if 256 <= row["raw_candidate_6_7"] < 0xFFFE]
    return {
        "schema": 1, "corpus_commit": manifest["commit"], "original_yaml_count": len(captures),
        "description": "Structural request-context audit; offsets alone do not establish RF layout or live authentication. Omitted requests remain omitted.",
        "context_counts": dict(Counter(row["request_context"] for row in rows)),
        "candidate_poll_frame_count": len(qualified), "positive_high_byte_candidates": high, "frames": rows,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = audit()
    if args.check:
        if json.loads(args.check.read_text()) != result:
            raise SystemExit("Remaining-time corpus audit differs")
        print(f"{result['original_yaml_count']} original YAML hashes and remaining-time evidence audit match")
    else:
        print(json.dumps(result, indent=2))
