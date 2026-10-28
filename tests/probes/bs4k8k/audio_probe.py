#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Build/run the silent audio probe after verifying its immutable dependency prefix."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, default=Path(".local/prefix/macos-arm64"))
    parser.add_argument("--renderer", action="store_true",
                        help="Also test muted, zero PCM at rate 0; requires OS service access.")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    prefix = args.prefix if args.prefix.is_absolute() else root / args.prefix
    build = root / ".local/build/bs4k8k-feasibility/audio"
    report = root / ".local/reports/bs4k8k-feasibility/audio"
    report.mkdir(parents=True, exist_ok=True)
    (report / "run.json").unlink(missing_ok=True)
    manifest_path = prefix / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    identity = manifest["identity"]
    checks = {
        "destination": identity["destination"] == "macos-arm64",
        "target": identity["target"] == "arm64-apple-macos15.4",
        "lock": identity["lock"] == json.loads((root / "dependencies/lock.json").read_text()),
        "installed_hashes": all(sha256(prefix / f["path"]) == f["sha256"] for f in manifest["files"]),
        "patch_hashes": all(sha256(root / p["path"]) == p["sha256"]
                            for d in identity["lock"]["dependencies"].values()
                            for p in d.get("patches", [])),
    }
    evidence = {"schema": 1, "prefix_checks": checks, "installed_files": len(manifest["files"]),
                "manifest_sha256_before": sha256(manifest_path), "commands": []}
    if not all(checks.values()):
        evidence["validity"] = "prefix_rejected"
        (report / "run.json").write_text(json.dumps(evidence, indent=2) + "\n")
        print(json.dumps(evidence))
        return 1
    build.mkdir(parents=True, exist_ok=True)
    source = root / "tests/probes/bs4k8k/audio_probe.mm"
    binary = build / "audio_probe"
    compile_command = ["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-target", identity["target"],
        f"-I{prefix / 'include'}", str(source), f"-L{prefix / 'lib'}", f"-Wl,-rpath,{prefix / 'lib'}",
        "-lavcodec", "-lavutil", "-lswresample", "-framework", "Foundation", "-framework", "AVFoundation",
        "-framework", "AudioToolbox", "-framework", "CoreMedia", "-o", str(binary)]

    def run(command, name):
        result = subprocess.run(command, cwd=root, capture_output=True, timeout=60)
        stdout = report / f"{name}.stdout"
        stderr = report / f"{name}.stderr"
        stdout.write_bytes(result.stdout)
        stderr.write_bytes(result.stderr)
        evidence["commands"].append({"argv": command, "exit": result.returncode,
            "command_sha256": hashlib.sha256(json.dumps(command).encode()).hexdigest(),
            "stdout_sha256": sha256(stdout), "stderr_sha256": sha256(stderr)})
        return result

    compiled = run(compile_command, "compile")
    if compiled.returncode:
        evidence["validity"] = "build_failed"
    else:
        result = run([str(binary)] + (["--renderer"] if args.renderer else []), "probe")
        evidence["source_sha256"] = sha256(source)
        evidence["runner_sha256"] = sha256(Path(__file__))
        evidence["binary_sha256"] = sha256(binary)
        if result.returncode != 2:
            evidence["validity"] = "unexpected_probe_exit"
        else:
            probe = json.loads(result.stdout)
            automatic = probe["downmix"]
            arib = probe["arib_default_downmix"]
            lfes = [r["actual_gains"] for r in arib["isolated_inputs"] if r["input"] in ("LFE", "LFE2")]
            assertions = {
                "sdk_mapping": probe["sdk_label_mapping"]["permutation_verified"],
                "negative_control": automatic["contributing_channels"] == 9 and not automatic["all_24_contribute"],
                "aac_configuration": probe["raw_aac_configuration"]["open_status"] == 0
                    and probe["raw_aac_configuration"]["channels_after_open"] == 24,
                "latm_decoder_absent": not probe["aac_latm_decoder_present"],
                "arib_contribution": arib["all_24_contribute"] and arib["all_finite"]
                    and arib["generated_matrix_matches_conversion"],
                "all_isolated_frames": len(arib["isolated_inputs"]) == 24
                    and all(r["converted_frames"] == 64 for r in arib["isolated_inputs"]),
                "lfe_routing": len(lfes) == 2 and all(abs(g[3] - 10 ** (-3 / 20)) < 1e-6
                    and all(x == 0 for i, x in enumerate(g) if i != 3) for g in lfes),
                "headroom_negative_control": arib["s16_stress"][0]["rail_samples"] == 0
                    and all(r["rail_samples"] == 384 for r in arib["s16_stress"][1:]),
            }
            if args.renderer:
                assertions["renderer_admission"] = len(probe["renderers"]) == 3 and all(r.get("pipeline_admission_observed", False)
                    and r.get("synchronizer_rate") == 0 and r.get("error_code") == 0
                    and r["format_status"] == 0 and r["sample_status"] == 0 for r in probe["renderers"])
            evidence["assertions"] = assertions
            evidence["validity"] = "observations_verified" if all(assertions.values()) else "observation_gap"
    evidence["manifest_sha256_after"] = sha256(manifest_path)
    if evidence["manifest_sha256_before"] != evidence["manifest_sha256_after"]:
        evidence["validity"] = "prefix_changed"
    evidence["head"] = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip()
    evidence["sdk"] = subprocess.check_output(["xcrun", "--show-sdk-version"], text=True).strip()
    evidence["host"] = subprocess.check_output(["sw_vers"], text=True).strip()
    (report / "run.json").write_text(json.dumps(evidence, indent=2) + "\n")
    print(json.dumps({"validity": evidence["validity"], "assertions": evidence.get("assertions", {}),
                      "report": str(report / "run.json")}))
    return 0 if evidence["validity"] == "observations_verified" else 2


if __name__ == "__main__":
    raise SystemExit(main())
