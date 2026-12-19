"""Original-source integrity, security and evidence-boundary regressions."""
from pathlib import Path
import copy
import importlib.util
import json
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("laberning_corpus", ROOT / "tools/laberning_corpus.py")
corpus = importlib.util.module_from_spec(spec)
spec.loader.exec_module(corpus)

class OriginalCorpusTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.manifest, cls.loaded = corpus.load_captures()
        cls.by_id = {doc["id"]:(entry,doc) for entry,doc in cls.loaded}

    def test_pinned_original_inventory_and_existing_copies(self):
        previous = json.loads((ROOT / self.manifest['historical_manifest']).read_text())
        previous_paths = {e['upstream_path'] for e in previous['entries']}
        current_paths = {e['upstream_path'] for e, _ in self.loaded}
        self.assertTrue(previous_paths <= current_paths)
        self.assertEqual(len(self.loaded), 314)
        self.assertEqual(sum(e['in_upstream_snapshot'] for e, _ in self.loaded), 305)
        self.assertEqual(sum(len(d['frames']) for e, d in self.loaded), 2395)
        for entry, _ in self.loaded:
            for historical in entry.get('history', []):
                data = (ROOT / historical['local_path']).read_bytes()
                self.assertEqual(corpus.digest(data), historical['sha256'])
                self.assertEqual(corpus.git_blob(data), historical['git_blob_sha1'])
        self.assertEqual(len(self.manifest['excluded_inventory']), 18)
        self.assertTrue(all(d.get('phy', 'io_868') == 'io_868' for _, d in self.loaded))

    def test_naia_stopped_override_ack_does_not_match_independent_readbacks(self):
        _, capture = self.by_id["atlantic_naia_exchange_write_override_length_sx1276"]
        self.assertEqual(capture["key"], "unknown")
        frames = capture["frames"]
        self.assertTrue(all(frame["crc"] == "absent" for frame in frames))
        wire = [bytes.fromhex(frame["hex"])[8:] for frame in frames]

        self.assertEqual(wire[2], bytes.fromhex("4A 5A 00 01 00 18"))
        self.assertEqual(wire[3], bytes.fromhex("4B 5A 00 01"))
        self.assertEqual(wire[8], bytes.fromhex("4A 5B 00 01 00 01"))
        self.assertEqual(wire[9], bytes.fromhex("4B 5B 00 01"))
        self.assertEqual(wire[17], bytes.fromhex("4B 5C 00 01 40"))
        for index, offset, expected in (
            (20, 0x00F1, "80 00 00"),
            (28, 0x0063, "80 00"),
            (36, 0x012C, "80 00 00 00 00"),
            (44, 0x02DD, "80 00 00"),
        ):
            self.assertEqual(int.from_bytes(wire[index][6:8], "big"), offset)
            handle = wire[index + 3][1]
            self.assertEqual(wire[index + 5], bytes((0x4B, handle, 0, 1)) + bytes.fromhex(expected))
            self.assertEqual(wire[index + 7], bytes((0x4B, handle, 0, 0)))

    def test_malicio_dated_absence_readback_keeps_phase_and_hour_resolution(self):
        entry, doc = self.by_id["thermor_malicio_exchange_dated_absence_answers"]
        self.assertIn("reconstructed_reply_headers", entry["evidence"])
        self.assertEqual(doc["key"], "unknown")
        self.assertTrue(all(f["crc"] == "absent" and "t_ms" not in f for f in doc["frames"]))
        answers = [bytes.fromhex(f["hex"])[10:] for f in doc["frames"]]
        flag = [a[3] for a in answers if a[:3] == b"\x60\x00\x53"]
        self.assertEqual(flag, [1, 0, 2])
        for register, acknowledged_minute in ((0x62, 25), (0x63, 35)):
            ack, = [a for a in answers if a[:3] == bytes((0x61, 0, register))]
            readback, = [a for a in answers if a[:3] == bytes((0x60, 0, register))]
            self.assertEqual(ack[4:6], bytes((acknowledged_minute, 14)))
            self.assertEqual(readback[4:6], bytes((0, 14)))

    def test_historical_favourite_captures_are_not_independent_of_promoted_copies(self):
        for historical, historical_doc in corpus.load_experimental_favorites():
            current, current_doc = self.by_id[historical["id"]]
            published = historical["published_revision"]
            self.assertEqual(published["commit"], current["source_commit"])
            for key in ("git_blob_sha1", "sha256", "local_path"):
                self.assertEqual(published[key], current[key])
            identical_blob = current["sha256"] == historical["sha256"]
            self.assertEqual(
                published["relation"],
                "identical_blob" if identical_blob else "same_frame_records_revised_note",
            )
            self.assertFalse(published["independent_capture"])
            records = lambda doc: [{k: v for k, v in frame.items() if k != "note"} for frame in doc["frames"]]
            self.assertEqual(records(current_doc), records(historical_doc))

    def test_velux_keyed_rollcall_is_five_crc_preserved_receive_only_replies(self):
        _, doc = self.by_id["velux_window_discovery_keyed_rollcall_flipper_cc1101"]
        frames = doc["frames"]
        self.assertEqual(len(frames), 5)
        self.assertEqual({frame["freq"] for frame in frames}, {868250000, 868950000})
        self.assertEqual(len({bytes.fromhex(frame["hex"])[5:8] for frame in frames}), 5)
        for frame in frames:
            self.assertEqual((frame["dir"], frame["crc"]), ("rx", "present"))
            raw = bytes.fromhex(frame["hex"])
            self.assertEqual(raw[2:5], bytes.fromhex("C0 EE 11"))
            self.assertEqual(raw[8:11], bytes.fromhex("2B 01 01"))
            self.assertEqual(raw[11:14], raw[5:8])
            self.assertEqual(raw[14], 1)

    def test_guelma_evidence_has_no_requests_or_calypso_target(self):
        for identity in (
            "sauter_guelma_exchange_register_read",
            "sauter_guelma_exchange_register_write",
            "sauter_guelma_probe_status_fp_high",
        ):
            entry, doc = self.by_id[identity]
            self.assertIn("78385ecdbf18cb7b78a963aad9486bc22f4e5f8e", entry["source_url"])
            self.assertEqual(doc["key"], "unknown")
            self.assertTrue(all((f["dir"], f["crc"]) == ("rx", "absent") for f in doc["frames"]))
        frames = self.by_id["sauter_guelma_probe_status_fp_high"][1]["frames"]
        high, ordinary = (bytes.fromhex(frame["hex"])[9:] for frame in frames)
        self.assertEqual(high[-4:], b"\xff" * 4)
        self.assertEqual(ordinary[2:4], b"\0" * 2)

    def test_unenrolled_bursts_are_phy_evidence(self):
        import re

        for radio in ("sx1276", "sx1262", "lr1121"):
            for burst, flags in (("low_power", [True, False, False, False]),
                                 ("short", [False] * 4), ("somfy_default", [False] * 4)):
                entry, doc = self.by_id[f"unenrolled_window_opener_oneway_stop_{burst}_burst_{radio}"]
                frames = doc["frames"]
                self.assertEqual(len(frames), 4)
                self.assertTrue(all(f["dir"] == "tx" and f["freq"] == 868950000 for f in frames))
                wire = [bytes.fromhex(f["hex"]) for f in frames]
                self.assertEqual([bool(f[1] & 0x20) for f in wire], flags)
                self.assertEqual(len({f[:1]+f[2:] for f in wire}), 1)
                durations = [float(re.search(r"preamble ([0-9.]+) ms", f["note"])[1]) for f in frames]
                expected = [True] * 4 if burst == "somfy_default" else flags
                self.assertEqual([duration > 100 for duration in durations], expected)
                self.assertEqual(entry["physical_motion_evidence"], "unknown")
                if burst == "somfy_default":
                    self.assertEqual(entry["policy_era"], "historical_pre_ADR0119")

    def test_evidence_report_does_not_treat_fragment_or_rekeying_as_live_proof(self):
        report = {row["id"]: row for row in self.manifest["entries"]}
        self.assertIn("source_fragment_check_notes",
                      report["wisniowski_moto1000_exchange_session_interrupted_after_unconfirmed_stop"]["evidence"])
        self.assertIn("reconstruction_check_notes", report["velux_kux100_pairing_full"]["evidence"])
        self.assertEqual(report["somfy_smoove_oneway_short_press_on_air"]["evidence"],
                         ["sdr_on_air", "public_key_vector", "receive_only"])

    def test_original_sml_correspondence_keeps_ack_separate_from_queued_polls(self):
        ack = self.by_id["velux_sml_exchange_execute_ack_waiting_for_power_sx1262"][1]
        self.assertTrue(any(bytes.fromhex(f["hex"])[8:10] == bytes([4, 3]) for f in ack["frames"]))
        for author in ("hub", "remote"):
            doc = self.by_id[f"velux_sml_statuspoll_queued_by_{author}_sx1262"][1]
            queued = [bytes.fromhex(f["hex"])[9:] for f in doc["frames"]
                      if bytes.fromhex(f["hex"])[8:10] == bytes([4, 3])]
            self.assertTrue(queued)
            self.assertTrue(any(len(body) >= 8 and body[6:8] == bytes([0, 5]) for body in queued))

    def test_missing_inventory_entry_is_not_silent(self):
        manifest = copy.deepcopy(self.manifest)
        manifest["entries"].pop()
        with self.assertRaisesRegex(ValueError,"inventory regressed"):
            corpus.check_inventory(manifest)

    def test_changed_original_bytes_are_rejected(self):
        entry, document = self.loaded[0]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            original = (ROOT / entry["local_path"]).read_bytes()
            (root / "capture.yaml").write_bytes(original + b"\n")
            mutated = dict(entry, local_path="capture.yaml")
            with self.assertRaisesRegex(ValueError,"hash changed"):
                corpus.read_capture(root,mutated)

    def test_credentials_and_raw_key_fields_are_rejected(self):
        doc = copy.deepcopy(self.loaded[0][1])
        doc["system_key"] = "not-a-real-key"
        with self.assertRaisesRegex(ValueError,"unreviewed capture fields"):
            corpus.validate_document(doc,"synthetic negative")
        doc.pop("system_key")
        doc["key"] = "unreviewed-key"
        with self.assertRaisesRegex(ValueError,"public corpus keys"):
            corpus.validate_document(doc,"synthetic negative")

    def test_recoverable_key_material_must_be_public_rekeyed(self):
        entry, doc = self.by_id["somfy_izymo_dimmer_enrollment_add_controller_with_mac_sx1276"]
        doc = copy.deepcopy(doc)
        raw = bytearray.fromhex(doc["frames"][0]["hex"])
        raw[9] ^= 1
        doc["frames"][0]["hex"] = raw.hex()
        with self.assertRaisesRegex(Exception,"SECURITY"):
            corpus.validate_document(doc,"synthetic corrupted public key wrap")

    def test_upstream_transport_accept_is_not_physical_acceptance(self):
        for identity in ["wisniowski_moto1000_exchange_execute_partial_position_refused","wisniowski_moto1000_exchange_execute_parameter_unknown"]:
            entry, doc = self.by_id[identity]
            self.assertEqual(doc["expect"]["exchange"]["outcome"],"success")
            self.assertEqual(bytes.fromhex(doc["frames"][-1]["hex"])[8:],bytes([0xFE,0x28]))
            self.assertEqual(entry["physical_motion_evidence"],"unknown")

    def test_long_observer_capture_is_bounded_without_invented_subscription(self):
        entry,doc = self.by_id["velux_klf200_statuspoll_roundrobin_868_sx1262"]
        self.assertEqual(len(doc["frames"]),239)
        selected = corpus.sample_indices(doc["frames"])
        self.assertLessEqual(len(selected),32)
        self.assertIn(0,selected);self.assertIn(238,selected)
        self.assertEqual({f["freq"] for f in doc["frames"]},{868250000,868950000,869850000})
        self.assertEqual({bytes.fromhex(f["hex"])[8] for f in doc["frames"]},{3,4})
        self.assertEqual(doc["frames"][-1]["t_ms"],1434052)
        for f in doc["frames"]:
            raw = bytes.fromhex(f["hex"])
            if raw[8]==3:self.assertEqual(raw[9:],bytes.fromhex("01 FE 01 01 01 01 01 01 01 00"))

    def test_foreign_keyed_frames_remain_unknown(self):
        entry,doc = self.by_id["multi_somfy_unsolicited_status_burst"]
        self.assertEqual(doc["key"],"unknown")
        self.assertEqual(len(doc["frames"]),3)
        self.assertEqual({bytes.fromhex(f["hex"])[8] for f in doc["frames"]},{0x71})

    def test_masked_pairing_is_not_completed_by_the_importer(self):
        entry,doc = self.by_id["velux_ssl_pairing_key_exchange_setconfig_unanswered"]
        self.assertEqual([bytes.fromhex(f["hex"])[8] for f in doc["frames"]],[0x31,0x33,0x6F,0x6F,0x6F])
        self.assertEqual(doc["key"],"unknown")
        self.assertEqual(entry["origin"],"github-issue")

    def test_new_upstream_files_are_reported_without_failing_pinned_inventory(self):
        # Comparison is advisory: only an expected local fixture regression fails.
        from unittest.mock import patch
        seen = "\n".join("100644 blob " + e["git_blob_sha1"] + "\t" + e["upstream_path"] for e in self.manifest["entries"] if e["in_upstream_snapshot"])
        seen += "\n100644 blob " + "a"*40 + "\ttests/corpus/captures/new_capture.yaml\n"
        with patch.object(corpus.subprocess,"check_output",return_value=seen):
            result=corpus.compare_upstream(self.manifest,Path("unused"))
        self.assertEqual(result["new_upstream_files"],["tests/corpus/captures/new_capture.yaml"])
        corpus.check_inventory(self.manifest)

if __name__=="__main__":unittest.main()
