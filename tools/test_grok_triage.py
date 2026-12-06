"""Offline unit tests for grok_triage.py (no network, no API key needed).

Run: python3 -m unittest discover -s tools -p 'test_*.py' -v
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import grok_triage as gt  # noqa: E402

OPEN, NOISY, ARTIFACT = 5, 9, 20


def make_doc(num_channels: int = 32, faults_enabled: bool = True) -> dict:
    """A small simulator document with one fault of each type."""
    noise = [8.6 + 0.02 * (ch % 10) for ch in range(num_channels)]
    rate = [18.0 + (ch * 7) % 12 for ch in range(num_channels)]
    saturated = [0] * num_channels
    noise[OPEN], rate[OPEN] = 2.0, 0.0
    noise[NOISY], rate[NOISY] = 35.0, 1.0
    noise[ARTIFACT], rate[ARTIFACT] = 23.0, 360.0

    electrode_faults = [
        {"channel": OPEN, "type": "open_circuit"},
        {"channel": NOISY, "type": "high_noise"},
        {"channel": ARTIFACT, "type": "artifact"},
    ]
    return {
        "schema": gt.TELEMETRY_SCHEMA,
        "generator": "cyber_bci_sim",
        "implant_config": {"sample_rate_hz": 20000, "noise_floor_clamp_uv": 2.0},
        "runs": [
            {
                "label": "Test Array",
                "num_channels": num_channels,
                "frames": 50,
                "simulated_sec": 1.0,
                "firmware": {"ram_bytes": 2800, "packet_bytes": 32, "heap_allocs_in_hot_loop": 0},
                "realtime": {"deadline_us": 20000, "latency_mean_us": 30.0, "deadline_misses": 0},
                "bandwidth": {"raw_bps": 6400000, "telemetry_bps": 12800, "compression_x": 500.0},
                "link": {
                    "frames_expected": 50,
                    "packets_received": 51,
                    "packets_accepted": 47,
                    "crc_failures": 2,
                    "other_decode_errors": 0,
                    "replay_rejections": 1,
                    "sequence_gaps": 2,
                    "frames_missing": 3,
                },
                "spikes": {"detected_on_chip": 900, "decoded_from_accepted_frames": 850},
                "channels": {
                    "noise_rms_uv": noise,
                    "spike_rate_hz": rate,
                    "saturated_bins": saturated,
                },
                "ground_truth": {
                    "note": "simulation only",
                    "spikes_injected": 910,
                    "fault_injection": {
                        "enabled": faults_enabled,
                        "seed": 1337,
                        "electrode_faults": electrode_faults if faults_enabled else [],
                        "link_events": {
                            "corrupted_frames": [3, 17],
                            "dropped_frames": [30],
                            "replay_after_frames": [41],
                        },
                    },
                },
            }
        ],
    }


def make_result(classifications: dict[int, str]) -> dict:
    """A schema-valid Grok answer with one finding per channel."""
    return {
        "overall_status": "degraded",
        "summary": "Three electrodes are faulty and the link shows corruption.",
        "electrode_findings": [
            {
                "channels": [ch],
                "classification": label,
                "confidence": "high",
                "evidence": f"ch {ch} evidence",
                "recommended_action": "inspect",
            }
            for ch, label in classifications.items()
        ],
        "link_findings": [
            {
                "issue": "CRC failures",
                "severity": "warning",
                "evidence": "2 CRC failures",
                "security_relevance": "CRC cannot stop forgery",
                "recommended_action": "add AEAD",
            }
        ],
        "realtime_assessment": "Ample headroom.",
        "bandwidth_assessment": "Well under budget.",
        "next_steps": ["Re-reference channel 5", "Ship Phase 2 AEAD"],
    }


class FakeResponse:
    def __init__(self, payload: dict) -> None:
        self._body = json.dumps(payload).encode("utf-8")

    def read(self) -> bytes:
        return self._body

    def __enter__(self) -> "FakeResponse":
        return self

    def __exit__(self, *exc) -> None:
        return None


def api_envelope(result: dict, finish_reason: str = "stop") -> dict:
    return {
        "model": "grok-test",
        "choices": [
            {"message": {"role": "assistant", "content": json.dumps(result)},
             "finish_reason": finish_reason}
        ],
        "usage": {"prompt_tokens": 1200, "completion_tokens": 400, "total_tokens": 1600},
    }


def http_error(code: int, body: bytes = b'{"error":"nope"}') -> urllib.error.HTTPError:
    return urllib.error.HTTPError("https://api.x.ai/v1/chat/completions", code, "err", {},
                                  io.BytesIO(body))


class ScreeningTests(unittest.TestCase):
    def test_flags_exactly_the_faulty_channels(self) -> None:
        run = make_doc()["runs"][0]
        summary, flagged = gt.screen_channels(run)
        self.assertEqual({f["channel"] for f in flagged}, {OPEN, NOISY, ARTIFACT})
        self.assertEqual(summary["channels_flagged"], 3)

        by_ch = {f["channel"]: f for f in flagged}
        self.assertIn("noise_low", by_ch[OPEN]["screen_reasons"])
        self.assertIn("rate_low", by_ch[OPEN]["screen_reasons"])
        self.assertIn("noise_high", by_ch[NOISY]["screen_reasons"])
        self.assertIn("rate_high", by_ch[ARTIFACT]["screen_reasons"])

    def test_saturation_alone_flags_a_channel(self) -> None:
        run = make_doc()["runs"][0]
        run["channels"]["saturated_bins"][12] = 3
        _, flagged = gt.screen_channels(run)
        self.assertIn(12, {f["channel"] for f in flagged})

    def test_mismatched_arrays_are_rejected(self) -> None:
        run = make_doc()["runs"][0]
        run["channels"]["spike_rate_hz"].pop()
        with self.assertRaises(gt.TriageError):
            gt.screen_channels(run)

    def test_triage_input_hides_ground_truth_and_raw_arrays(self) -> None:
        doc = make_doc()
        triage_input = gt.build_triage_input(doc, doc["runs"][0])
        text = json.dumps(triage_input)
        self.assertNotIn("ground_truth", text)
        self.assertNotIn("open_circuit", text)
        self.assertNotIn("channels", {k for k in triage_input})  # no full per-channel arrays
        self.assertEqual(len(triage_input["flagged_channels"]), 3)


class RequestTests(unittest.TestCase):
    def test_request_uses_strict_json_schema(self) -> None:
        doc = make_doc()
        payload = gt.build_request(gt.build_triage_input(doc, doc["runs"][0]), "grok-x")
        self.assertEqual(payload["model"], "grok-x")
        self.assertEqual([m["role"] for m in payload["messages"]], ["system", "user"])
        fmt = payload["response_format"]
        self.assertEqual(fmt["type"], "json_schema")
        self.assertTrue(fmt["json_schema"]["strict"])
        schema = fmt["json_schema"]["schema"]
        self.assertEqual(set(schema["required"]), set(schema["properties"]))
        self.assertNotIn("ground_truth", json.dumps(payload))

    def test_call_grok_parses_structured_answer(self) -> None:
        result = make_result({OPEN: "open_circuit"})
        with mock.patch.object(gt.urllib.request, "urlopen",
                               return_value=FakeResponse(api_envelope(result))) as urlopen:
            parsed, usage = gt.call_grok({"model": "grok-test"}, "secret-key")
        self.assertEqual(parsed, result)
        self.assertEqual(usage["prompt_tokens"], 1200)
        request = urlopen.call_args[0][0]
        self.assertEqual(request.full_url, "https://api.x.ai/v1/chat/completions")
        self.assertEqual(request.get_header("Authorization"), "Bearer secret-key")

    def test_call_grok_retries_rate_limits(self) -> None:
        result = make_result({})
        responses = [http_error(429), FakeResponse(api_envelope(result))]

        def fake_urlopen(*_args, **_kwargs):
            item = responses.pop(0)
            if isinstance(item, Exception):
                raise item
            return item

        sleeps = []
        with mock.patch.object(gt.urllib.request, "urlopen", side_effect=fake_urlopen):
            parsed, _ = gt.call_grok({"model": "m"}, "k", sleep=sleeps.append)
        self.assertEqual(parsed, result)
        self.assertEqual(sleeps, [2])

    def test_auth_error_is_reported_without_leaking_the_key(self) -> None:
        with mock.patch.object(gt.urllib.request, "urlopen", side_effect=http_error(401)):
            with self.assertRaises(gt.TriageError) as ctx:
                gt.call_grok({"model": "m"}, "super-secret-key", sleep=lambda _s: None)
        self.assertEqual(ctx.exception.exit_code, gt.EXIT_API_ERROR)
        self.assertIn("401", str(ctx.exception))
        self.assertNotIn("super-secret-key", str(ctx.exception))

    def test_truncated_answer_is_an_error(self) -> None:
        envelope = api_envelope(make_result({}), finish_reason="length")
        with mock.patch.object(gt.urllib.request, "urlopen", return_value=FakeResponse(envelope)):
            with self.assertRaises(gt.TriageError):
                gt.call_grok({"model": "m"}, "k")


class ScoringTests(unittest.TestCase):
    def test_perfect_diagnosis(self) -> None:
        run = make_doc()["runs"][0]
        result = make_result({OPEN: "open_circuit", NOISY: "high_noise", ARTIFACT: "artifact"})
        score = gt.score_against_ground_truth(result, run)
        self.assertEqual(score["correctly_classified"], 3)
        self.assertEqual(score["missed"], 0)
        self.assertEqual(score["false_alarm_channels"], [])
        self.assertEqual(score["link_events_injected"]["dropped_frames"], 1)

    def test_wrong_type_missed_and_false_alarm(self) -> None:
        run = make_doc()["runs"][0]
        result = make_result(
            {OPEN: "open_circuit", NOISY: "artifact", ARTIFACT: "normal_variation", 2: "high_noise"}
        )
        score = gt.score_against_ground_truth(result, run)
        self.assertEqual(score["correctly_classified"], 1)
        self.assertEqual(score["detected_wrong_type"], 1)
        self.assertEqual(score["missed"], 1)
        self.assertEqual(score["false_alarm_channels"], [2])

    def test_no_score_without_fault_injection(self) -> None:
        run = make_doc(faults_enabled=False)["runs"][0]
        self.assertIsNone(gt.score_against_ground_truth(make_result({}), run))


class CliTests(unittest.TestCase):
    def setUp(self) -> None:
        handle, self.path = tempfile.mkstemp(suffix=".json")
        with os.fdopen(handle, "w") as fh:
            json.dump(make_doc(), fh)

    def tearDown(self) -> None:
        os.unlink(self.path)

    def run_main(self, args: list[str], env: dict[str, str] | None = None) -> tuple[int, str]:
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, env or {}, clear=True), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = gt.main(args)
        return code, out.getvalue()

    def test_dry_run_needs_no_key_and_prints_valid_json(self) -> None:
        code, out = self.run_main([self.path, "--dry-run"])
        self.assertEqual(code, gt.EXIT_OK)
        printed = json.loads(out)
        self.assertEqual(printed["endpoint"], "https://api.x.ai/v1/chat/completions")
        self.assertEqual(len(printed["requests"]), 1)
        self.assertEqual(printed["requests"][0]["model"], gt.DEFAULT_MODEL)

    def test_model_can_come_from_environment(self) -> None:
        _, out = self.run_main([self.path, "--dry-run"], env={"XAI_MODEL": "grok-env"})
        self.assertEqual(json.loads(out)["requests"][0]["model"], "grok-env")

    def test_missing_key_is_a_config_error(self) -> None:
        code, _ = self.run_main([self.path])
        self.assertEqual(code, gt.EXIT_CONFIG_ERROR)

    def test_bad_run_index_is_an_input_error(self) -> None:
        code, _ = self.run_main([self.path, "--run", "4", "--dry-run"])
        self.assertEqual(code, gt.EXIT_INPUT_ERROR)

    def test_wrong_schema_is_rejected(self) -> None:
        with open(self.path, "w") as fh:
            json.dump({"schema": "something-else", "runs": []}, fh)
        code, _ = self.run_main([self.path, "--dry-run"])
        self.assertEqual(code, gt.EXIT_INPUT_ERROR)

    def test_full_report_with_mocked_api(self) -> None:
        result = make_result({OPEN: "open_circuit", NOISY: "high_noise", ARTIFACT: "artifact"})
        with mock.patch.object(gt.urllib.request, "urlopen",
                               return_value=FakeResponse(api_envelope(result))):
            code, out = self.run_main([self.path], env={"XAI_API_KEY": "k"})
        self.assertEqual(code, gt.EXIT_OK)
        self.assertIn("Status: DEGRADED", out)
        self.assertIn("3/3 faulty channels classified correctly", out)
        self.assertIn("Tokens: prompt 1200, completion 400", out)


if __name__ == "__main__":
    unittest.main()
