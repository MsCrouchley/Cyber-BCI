#!/usr/bin/env python3
"""Grok-powered telemetry triage for the Cyber-BCI implant simulator.

Reads the JSON that ``cyber_bci_sim --json`` prints, screens every electrode
for statistical outliers on the host, and asks the xAI Grok API to diagnose
the likely physical cause of each anomaly, judge link integrity and security,
and recommend next steps. The answer comes back as schema-constrained JSON and
is rendered as an engineering report.

Design rules:
  * Host side only. Nothing here runs on, or is needed by, the implant firmware.
  * Deterministic code detects; the model diagnoses. Outlier screening is plain
    statistics (median / MAD), so Grok explains numbers it is handed instead of
    hunting through raw arrays.
  * Data minimization. Only aggregate device-health metrics leave the machine:
    no raw samples, no spike trains, no per-frame data.
  * Blind evaluation. The simulator's ``ground_truth`` block is removed before
    the request is built, then used afterwards to score Grok's diagnosis.

Usage:
  ./bin/cyber_bci_sim --ch64-only --json --inject-faults | python3 tools/grok_triage.py
  python3 tools/grok_triage.py run.json --dry-run      # show the exact request, no key needed

Requires Python 3.9+ and no third-party packages. Set XAI_API_KEY to call the API.
Educational simulation only; not for clinical or diagnostic use.
"""

from __future__ import annotations

import argparse
import json
import os
import statistics
import sys
import textwrap
import time
import urllib.error
import urllib.request
from typing import Any

TELEMETRY_SCHEMA = "cyber-bci.telemetry.v1"
DEFAULT_MODEL = "grok-4.7"
DEFAULT_BASE_URL = "https://api.x.ai/v1"
USER_AGENT = "cyber-bci-grok-triage/0.1"

# Outlier screen thresholds.
ROBUST_Z_LIMIT = 3.5          # Iglewicz & Hoaglin modified z-score cutoff
LOW_RATE_FRACTION = 0.2       # flag channels firing below 20% of the array median
MAD_FLOOR_FRACTION = 0.05     # keep very uniform arrays from flagging tiny deviations
MAX_FLAGGED_CHANNELS = 256    # cap what is sent if an array is badly degraded

FAULT_LABELS = ("open_circuit", "high_noise", "artifact")
CLASSIFICATIONS = FAULT_LABELS + ("normal_variation", "unknown")

RETRYABLE_HTTP = {429, 500, 502, 503, 504}

EXIT_OK = 0
EXIT_INPUT_ERROR = 1
EXIT_CONFIG_ERROR = 2
EXIT_API_ERROR = 3


class TriageError(Exception):
    """Raised for problems the user can fix; carries a process exit code."""

    def __init__(self, message: str, exit_code: int) -> None:
        super().__init__(message)
        self.exit_code = exit_code


# ---------------------------------------------------------------------------
# Structured output contract
# ---------------------------------------------------------------------------

TRIAGE_RESPONSE_SCHEMA: dict[str, Any] = {
    "type": "object",
    "properties": {
        "overall_status": {"type": "string", "enum": ["nominal", "degraded", "critical"]},
        "summary": {"type": "string"},
        "electrode_findings": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "channels": {"type": "array", "items": {"type": "integer"}},
                    "classification": {"type": "string", "enum": list(CLASSIFICATIONS)},
                    "confidence": {"type": "string", "enum": ["low", "medium", "high"]},
                    "evidence": {"type": "string"},
                    "recommended_action": {"type": "string"},
                },
                "required": [
                    "channels",
                    "classification",
                    "confidence",
                    "evidence",
                    "recommended_action",
                ],
                "additionalProperties": False,
            },
        },
        "link_findings": {
            "type": "array",
            "items": {
                "type": "object",
                "properties": {
                    "issue": {"type": "string"},
                    "severity": {"type": "string", "enum": ["info", "warning", "critical"]},
                    "evidence": {"type": "string"},
                    "security_relevance": {"type": "string"},
                    "recommended_action": {"type": "string"},
                },
                "required": [
                    "issue",
                    "severity",
                    "evidence",
                    "security_relevance",
                    "recommended_action",
                ],
                "additionalProperties": False,
            },
        },
        "realtime_assessment": {"type": "string"},
        "bandwidth_assessment": {"type": "string"},
        "next_steps": {"type": "array", "items": {"type": "string"}},
    },
    "required": [
        "overall_status",
        "summary",
        "electrode_findings",
        "link_findings",
        "realtime_assessment",
        "bandwidth_assessment",
        "next_steps",
    ],
    "additionalProperties": False,
}

SYSTEM_PROMPT = """\
You are a firmware diagnostics engineer reviewing telemetry from a SIMULATED \
intracortical brain-computer interface implant. This is an educational simulator, \
not a medical device, and nothing you write is clinical advice.

You receive aggregate device-health metrics computed on the host. You never see raw \
neural data. Electrode statistics are given only for channels that a robust outlier \
screen (median/MAD modified z-score) flagged; unlisted channels screened as normal.

How the implant's signal chain works:
- 20 kHz sampling, 300-6000 Hz bandpass, then a negative threshold at \
-threshold_sigma times an online estimate of each channel's noise RMS.
- The noise estimate is clamped to a minimum of noise_floor_clamp_uv. Samples beyond \
3 sigma are excluded from the noise update, and detections are followed by a \
refractory period (refractory_ms).
- Spike counts are 4-bit saturating per 20 ms frame (max_spike_count_per_frame).
- Telemetry frames carry a monotonic sequence number and a CRC-16. They are NOT \
encrypted or authenticated yet. The host rejects any frame whose sequence number is \
not newer than the last accepted one (counted as replay_rejections). Sequence gaps \
reveal frames that never arrived intact; frames that failed CRC also appear as gaps.

Classify every flagged channel with exactly one label, grouping channels that share \
a label and a cause:
- open_circuit: broken lead or delaminated site; the input carries only amplifier noise.
- high_noise: impedance rise or electromagnetic pickup raises the broadband noise floor.
- artifact: non-neural transients (movement, stimulation, crosstalk) cause threshold \
crossings.
- normal_variation: statistically unusual but physiologically plausible.
- unknown: none of the above fits the evidence.

Rules:
- Reason from the numbers provided and quote them in evidence. Never invent channels, \
metrics, or events.
- Every flagged channel must appear in exactly one electrode finding.
- For the link, separate accidental corruption from possible adversarial activity, and \
say what the current CRC-only protection can and cannot detect.
- Keep each text field to three sentences or fewer.
"""


# ---------------------------------------------------------------------------
# Input handling and host-side screening
# ---------------------------------------------------------------------------


def load_telemetry(source: str | None) -> dict[str, Any]:
    """Load simulator JSON from a file path, or from stdin when source is None or '-'."""
    try:
        if source in (None, "-"):
            if sys.stdin.isatty():
                raise TriageError(
                    "No input. Pipe in `cyber_bci_sim --json` output or pass a JSON file path.",
                    EXIT_INPUT_ERROR,
                )
            text = sys.stdin.read()
        else:
            with open(source, encoding="utf-8") as fh:
                text = fh.read()
    except OSError as exc:
        raise TriageError(f"Cannot read input: {exc}", EXIT_INPUT_ERROR) from exc

    try:
        doc = json.loads(text)
    except json.JSONDecodeError as exc:
        raise TriageError(
            f"Input is not valid JSON ({exc}). Did you forget --json on cyber_bci_sim?",
            EXIT_INPUT_ERROR,
        ) from exc

    if not isinstance(doc, dict) or doc.get("schema") != TELEMETRY_SCHEMA:
        raise TriageError(
            f"Unexpected input schema; expected '{TELEMETRY_SCHEMA}'.", EXIT_INPUT_ERROR
        )
    if not doc.get("runs"):
        raise TriageError("Input contains no simulation runs.", EXIT_INPUT_ERROR)
    return doc


def _percentile(sorted_values: list[float], fraction: float) -> float:
    if not sorted_values:
        return 0.0
    idx = min(len(sorted_values) - 1, max(0, round(fraction * (len(sorted_values) - 1))))
    return sorted_values[idx]


def median_mad(values: list[float]) -> tuple[float, float]:
    """Median and median absolute deviation (MAD)."""
    median = statistics.median(values)
    return median, statistics.median([abs(v - median) for v in values])


def describe(values: list[float]) -> dict[str, float]:
    """Rounded median, MAD, and 10th/90th percentiles for the summary Grok sees."""
    ordered = sorted(values)
    median, mad = median_mad(ordered)
    return {
        "median": round(median, 2),
        "mad": round(mad, 3),
        "p10": round(_percentile(ordered, 0.10), 2),
        "p90": round(_percentile(ordered, 0.90), 2),
    }


def robust_z(value: float, median: float, mad: float) -> float:
    """Modified z-score, with the MAD floored so uniform arrays stay sane."""
    scale = max(mad, MAD_FLOOR_FRACTION * abs(median), 1e-9)
    return 0.6745 * (value - median) / scale


def screen_channels(run: dict[str, Any]) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    """Flag electrodes whose noise floor, firing rate, or saturation is anomalous."""
    channels = run["channels"]
    noise = [float(v) for v in channels["noise_rms_uv"]]
    rate = [float(v) for v in channels["spike_rate_hz"]]
    saturated = [int(v) for v in channels["saturated_bins"]]
    if not (len(noise) == len(rate) == len(saturated) == run["num_channels"]):
        raise TriageError("Per-channel arrays do not match num_channels.", EXIT_INPUT_ERROR)

    noise_median, noise_mad = median_mad(noise)
    rate_median, rate_mad = median_mad(rate)

    flagged: list[dict[str, Any]] = []
    for ch, (n, r, s) in enumerate(zip(noise, rate, saturated)):
        nz = robust_z(n, noise_median, noise_mad)
        rz = robust_z(r, rate_median, rate_mad)
        reasons = []
        if nz > ROBUST_Z_LIMIT:
            reasons.append("noise_high")
        elif nz < -ROBUST_Z_LIMIT:
            reasons.append("noise_low")
        if rz > ROBUST_Z_LIMIT:
            reasons.append("rate_high")
        elif rz < -ROBUST_Z_LIMIT or (
            rate_median > 0 and r < LOW_RATE_FRACTION * rate_median
        ):
            reasons.append("rate_low")
        if s > 0:
            reasons.append("saturating")
        if reasons:
            flagged.append(
                {
                    "channel": ch,
                    "noise_rms_uv": round(n, 2),
                    "noise_robust_z": round(nz, 1),
                    "spike_rate_hz": round(r, 1),
                    "rate_robust_z": round(rz, 1),
                    "saturated_bins": s,
                    "screen_reasons": reasons,
                }
            )

    summary = {
        "channels_total": run["num_channels"],
        "channels_flagged": len(flagged),
        "noise_rms_uv": describe(noise),
        "spike_rate_hz": describe(rate),
        "screen_method": (
            f"modified z-score 0.6745*(x-median)/MAD with |z|>{ROBUST_Z_LIMIT}, "
            f"or rate below {int(LOW_RATE_FRACTION * 100)}% of median, or any saturated bins"
        ),
    }
    if len(flagged) > MAX_FLAGGED_CHANNELS:
        summary["flagged_list_truncated_to"] = MAX_FLAGGED_CHANNELS
        flagged = sorted(
            flagged,
            key=lambda f: max(abs(f["noise_robust_z"]), abs(f["rate_robust_z"])),
            reverse=True,
        )[:MAX_FLAGGED_CHANNELS]
        flagged.sort(key=lambda f: f["channel"])
    return summary, flagged


def build_triage_input(doc: dict[str, Any], run: dict[str, Any]) -> dict[str, Any]:
    """Assemble exactly what Grok will see. Ground truth is never included."""
    summary, flagged = screen_channels(run)
    return {
        "device": {
            "label": run["label"],
            "num_channels": run["num_channels"],
            "simulated_sec": run["simulated_sec"],
            "frames": run["frames"],
        },
        "implant_config": doc.get("implant_config", {}),
        "firmware": run["firmware"],
        "realtime": run["realtime"],
        "bandwidth": run["bandwidth"],
        "link": run["link"],
        "spikes": run["spikes"],
        "channel_screen": summary,
        "flagged_channels": flagged,
    }


# ---------------------------------------------------------------------------
# xAI API
# ---------------------------------------------------------------------------


def build_request(triage_input: dict[str, Any], model: str) -> dict[str, Any]:
    """Chat Completions request body with a strict JSON-schema response format."""
    user_prompt = (
        "Triage this telemetry run and return your findings in the required JSON format.\n\n"
        + json.dumps(triage_input, indent=2)
    )
    return {
        "model": model,
        "messages": [
            {"role": "system", "content": SYSTEM_PROMPT},
            {"role": "user", "content": user_prompt},
        ],
        "response_format": {
            "type": "json_schema",
            "json_schema": {
                "name": "implant_telemetry_triage",
                "schema": TRIAGE_RESPONSE_SCHEMA,
                "strict": True,
            },
        },
    }


def call_grok(
    payload: dict[str, Any],
    api_key: str,
    base_url: str = DEFAULT_BASE_URL,
    timeout: float = 120.0,
    retries: int = 2,
    sleep=time.sleep,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """POST the request and return (parsed triage JSON, usage info)."""
    url = base_url.rstrip("/") + "/chat/completions"
    body = json.dumps(payload).encode("utf-8")
    headers = {
        "Authorization": f"Bearer {api_key}",
        "Content-Type": "application/json",
        "User-Agent": USER_AGENT,
    }

    response_text = ""
    for attempt in range(retries + 1):
        request = urllib.request.Request(url, data=body, headers=headers, method="POST")
        try:
            with urllib.request.urlopen(request, timeout=timeout) as resp:
                response_text = resp.read().decode("utf-8")
            break
        except urllib.error.HTTPError as exc:
            detail = exc.read().decode("utf-8", errors="replace")[:500]
            if exc.code in RETRYABLE_HTTP and attempt < retries:
                sleep(2 ** (attempt + 1))
                continue
            hint = ""
            if exc.code == 401:
                hint = " Check that XAI_API_KEY is valid."
            elif exc.code in (400, 404):
                hint = " Check the model name (--model or XAI_MODEL)."
            raise TriageError(
                f"xAI API returned HTTP {exc.code}.{hint} Response: {detail}", EXIT_API_ERROR
            ) from exc
        except OSError as exc:  # URLError, connection resets, and socket timeouts
            if attempt < retries:
                sleep(2 ** (attempt + 1))
                continue
            raise TriageError(f"Could not reach the xAI API: {exc}", EXIT_API_ERROR) from exc

    try:
        data = json.loads(response_text)
        choice = data["choices"][0]
        content = choice["message"]["content"]
    except (json.JSONDecodeError, KeyError, IndexError, TypeError) as exc:
        raise TriageError(
            f"Unexpected API response shape: {response_text[:300]}", EXIT_API_ERROR
        ) from exc

    if choice.get("finish_reason") == "length":
        raise TriageError("Grok's answer was cut off (finish_reason=length).", EXIT_API_ERROR)

    try:
        result = json.loads(content)
    except (json.JSONDecodeError, TypeError) as exc:
        raise TriageError(
            f"Grok did not return valid JSON: {str(content)[:300]}", EXIT_API_ERROR
        ) from exc

    missing = [k for k in TRIAGE_RESPONSE_SCHEMA["required"] if k not in result]
    if missing:
        raise TriageError(f"Grok's answer is missing fields: {missing}", EXIT_API_ERROR)

    usage = data.get("usage") or {}
    usage_info = {"model": data.get("model", payload["model"])}
    for key in ("prompt_tokens", "completion_tokens", "total_tokens"):
        if key in usage:
            usage_info[key] = usage[key]
    return result, usage_info


# ---------------------------------------------------------------------------
# Scoring and reporting
# ---------------------------------------------------------------------------


def score_against_ground_truth(
    result: dict[str, Any], run: dict[str, Any]
) -> dict[str, Any] | None:
    """Compare Grok's channel classifications with the faults the simulator injected."""
    injection = run.get("ground_truth", {}).get("fault_injection", {})
    if not injection.get("enabled"):
        return None

    truth = {int(f["channel"]): f["type"] for f in injection.get("electrode_faults", [])}
    predicted: dict[int, str] = {}
    for finding in result.get("electrode_findings", []):
        for ch in finding.get("channels", []):
            predicted.setdefault(int(ch), finding.get("classification", "unknown"))

    per_type = {label: {"injected": 0, "correct": 0} for label in FAULT_LABELS}
    correct = wrong_type = missed = 0
    for ch, fault in truth.items():
        per_type.setdefault(fault, {"injected": 0, "correct": 0})
        per_type[fault]["injected"] += 1
        guess = predicted.get(ch)
        if guess == fault:
            correct += 1
            per_type[fault]["correct"] += 1
        elif guess in FAULT_LABELS:
            wrong_type += 1
        else:
            missed += 1

    false_alarms = sorted(
        ch for ch, label in predicted.items() if label in FAULT_LABELS and ch not in truth
    )
    return {
        "faulty_channels": len(truth),
        "correctly_classified": correct,
        "detected_wrong_type": wrong_type,
        "missed": missed,
        "false_alarm_channels": false_alarms,
        "per_type": per_type,
        "link_events_injected": {
            name: len(frames) for name, frames in injection.get("link_events", {}).items()
        },
    }


def _format_channels(channels: list[int]) -> str:
    if len(channels) > 24:
        shown = ", ".join(str(c) for c in channels[:24])
        return f"{shown}, ... (+{len(channels) - 24} more)"
    return ", ".join(str(c) for c in channels)


def _wrap(text: str, indent: str) -> str:
    return textwrap.fill(
        text, width=88, initial_indent=indent, subsequent_indent=indent
    )


def render_report(
    run: dict[str, Any],
    triage_input: dict[str, Any],
    result: dict[str, Any],
    usage: dict[str, Any],
    score: dict[str, Any] | None,
) -> str:
    lines = []
    title = (
        f"Cyber-BCI Grok Triage: {run['label']} "
        f"({run['num_channels']} ch, {run['simulated_sec']:.2f} s)"
    )
    lines += [title, "=" * len(title)]
    lines.append(
        f"Status: {result['overall_status'].upper()}    Model: {usage.get('model', '?')}    "
        f"Flagged channels: {triage_input['channel_screen']['channels_flagged']}"
        f"/{triage_input['channel_screen']['channels_total']}"
    )
    lines += ["", _wrap(result["summary"], ""), ""]

    lines.append("Electrode findings")
    if not result["electrode_findings"]:
        lines.append("  (none)")
    for f in result["electrode_findings"]:
        lines.append(
            f"  [{f['confidence'].upper()}] {f['classification']}: "
            f"ch {_format_channels(f['channels'])}"
        )
        lines.append(_wrap("Evidence: " + f["evidence"], "      "))
        lines.append(_wrap("Action:   " + f["recommended_action"], "      "))
    lines.append("")

    lines.append("Link & security findings")
    if not result["link_findings"]:
        lines.append("  (none)")
    for f in result["link_findings"]:
        lines.append(f"  [{f['severity'].upper()}] {f['issue']}")
        lines.append(_wrap("Evidence: " + f["evidence"], "      "))
        lines.append(_wrap("Security: " + f["security_relevance"], "      "))
        lines.append(_wrap("Action:   " + f["recommended_action"], "      "))
    lines.append("")

    lines.append("Real-time budget")
    lines.append(_wrap(result["realtime_assessment"], "  "))
    lines.append("Bandwidth")
    lines.append(_wrap(result["bandwidth_assessment"], "  "))
    lines.append("")

    lines.append("Next steps")
    for i, step in enumerate(result["next_steps"], 1):
        lines.append(_wrap(f"{i}. {step}", "  "))

    if score is not None:
        lines += ["", "Ground-truth check (simulation only; hidden from Grok)"]
        lines.append(
            _wrap(
                f"{score['correctly_classified']}/{score['faulty_channels']} faulty channels "
                f"classified correctly, {score['detected_wrong_type']} flagged with the wrong "
                f"type, {score['missed']} missed, "
                f"{len(score['false_alarm_channels'])} false alarms.",
                "  ",
            )
        )
        per_type = ", ".join(
            f"{label} {v['correct']}/{v['injected']}" for label, v in score["per_type"].items()
        )
        lines.append(f"  By type: {per_type}")
        if score["false_alarm_channels"]:
            lines.append(f"  False alarms: ch {_format_channels(score['false_alarm_channels'])}")

    tokens = [
        f"{k.replace('_tokens', '')} {usage[k]}"
        for k in ("prompt_tokens", "completion_tokens")
        if k in usage
    ]
    if tokens:
        lines += ["", "Tokens: " + ", ".join(tokens)]
    lines += ["", "Educational simulation only. Not for clinical or diagnostic use."]
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Diagnose Cyber-BCI simulator telemetry with the xAI Grok API.",
        epilog="Example: ./bin/cyber_bci_sim --ch64-only --json --inject-faults | "
        "python3 tools/grok_triage.py",
    )
    parser.add_argument(
        "input", nargs="?", help="Simulator JSON file (default: read from stdin)"
    )
    parser.add_argument(
        "--model",
        default=os.environ.get("XAI_MODEL", DEFAULT_MODEL),
        help=f"Grok model ID (default: $XAI_MODEL or {DEFAULT_MODEL})",
    )
    parser.add_argument(
        "--base-url",
        default=os.environ.get("XAI_BASE_URL", DEFAULT_BASE_URL),
        help=f"API base URL (default: $XAI_BASE_URL or {DEFAULT_BASE_URL})",
    )
    parser.add_argument(
        "--run", type=int, default=None, help="Triage only this run index (default: all)"
    )
    parser.add_argument(
        "--format", choices=("text", "json"), default="text", help="Output format"
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print the exact request body that would be sent, then exit (no API key needed)",
    )
    parser.add_argument("--timeout", type=float, default=120.0, help="Request timeout (s)")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        doc = load_telemetry(args.input)
        runs = doc["runs"]
        if args.run is not None:
            if not 0 <= args.run < len(runs):
                raise TriageError(
                    f"--run {args.run} is out of range (input has {len(runs)} run(s)).",
                    EXIT_INPUT_ERROR,
                )
            runs = [runs[args.run]]

        prepared = []
        for run in runs:
            triage_input = build_triage_input(doc, run)
            prepared.append((run, triage_input, build_request(triage_input, args.model)))

        if args.dry_run:
            endpoint = args.base_url.rstrip("/") + "/chat/completions"
            print(
                json.dumps(
                    {"endpoint": endpoint, "requests": [p for _, _, p in prepared]}, indent=2
                )
            )
            print(
                f"[dry run] {len(prepared)} request(s) built; nothing was sent.",
                file=sys.stderr,
            )
            return EXIT_OK

        api_key = os.environ.get("XAI_API_KEY", "").strip()
        if not api_key:
            raise TriageError(
                "XAI_API_KEY is not set. Export your xAI API key, or use --dry-run to "
                "inspect the request without sending it.",
                EXIT_CONFIG_ERROR,
            )

        outputs = []
        for run, triage_input, payload in prepared:
            result, usage = call_grok(
                payload, api_key, base_url=args.base_url, timeout=args.timeout
            )
            score = score_against_ground_truth(result, run)
            if args.format == "json":
                outputs.append(
                    {
                        "run_label": run["label"],
                        "usage": usage,
                        "triage": result,
                        "ground_truth_score": score,
                    }
                )
            else:
                outputs.append(render_report(run, triage_input, result, usage, score))

        if args.format == "json":
            print(json.dumps(outputs, indent=2))
        else:
            print("\n\n".join(outputs))
        return EXIT_OK
    except TriageError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    sys.exit(main())
