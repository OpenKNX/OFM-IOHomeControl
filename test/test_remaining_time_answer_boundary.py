"""A new exchange from the same sender supersedes an unanswered read."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from audit_remaining_time_corpus import audit, audit_capture


def wire(ctrl, destination, source, cmd, data=""):
    return {"hex": f"{ctrl:02x} 00 {destination:06x} {source:06x} {cmd:02x} {data}", "crc": "absent"}


class RemainingTimeAnswerBoundary(unittest.TestCase):
    def test_new_start_purges_old_request_but_unrelated_sender_does_not(self):
        entry = {
            "id": "test", "local_path": "synthetic",
            "upstream_path": "statuspoll/test.yaml", "classification": "synthetic_reference",
        }
        hub, actuator, other = 0xC0FFEE, 0xB1C2D3, 0xA1B2C3
        read = wire(0x40, actuator, hub, 0x03, "03 00 00")
        reply = wire(0x80, hub, actuator, 0x04, "00 00 00 00 00 00 01 00")
        newer = wire(0x40, other, hub, 0x25, "00")
        unrelated = wire(0x40, actuator, other, 0x00)
        doc = {"key": "unknown", "frames": [read, unrelated, reply, reply, read, newer, reply]}
        rows = audit_capture(entry, doc)
        self.assertEqual([row["captured_request_index"] for row in rows], [0, None, None])
        self.assertEqual(rows[1]["request_context"], "unknown_request_context")
        self.assertEqual(rows[2]["request_context"], "unknown_request_context")

    def test_current_originals_include_captured_and_omitted_requests(self):
        result = audit()
        self.assertGreater(result["context_counts"]["captured_main_info_request"], 0)
        self.assertGreater(result["context_counts"]["statuspoll_documented_request_omitted"], 0)
        self.assertGreater(result["candidate_poll_frame_count"], 0)


if __name__ == "__main__":
    unittest.main()
