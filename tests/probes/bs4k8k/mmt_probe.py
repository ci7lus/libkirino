#!/usr/bin/env python3
"""Run pinned synthetic MMT/B62 feasibility checks without product integration."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def provenance(source, expected):
    revision = subprocess.check_output(["git", "-C", str(source), "rev-parse", "HEAD"], text=True, timeout=30).strip()
    status = subprocess.check_output(["git", "-C", str(source), "status", "--porcelain"], text=True, timeout=30)
    if revision != expected or status:
        raise RuntimeError(f"Pinned clean source required for {source}")
    paths = subprocess.check_output(["git", "-C", str(source), "ls-files", "-z"], timeout=30).split(b"\0")
    files = {path.decode(): sha256(source / path.decode()) for path in paths if path}
    digest = hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()
    return {"source": str(source), "revision": revision, "status": status,
            "tracked_files_sha256": digest, "files": files}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tlv-source", type=Path, required=True)
    parser.add_argument("--b62-source", type=Path, required=True)
    parser.add_argument("--integration-source", type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    build = root / ".local/build/bs4k8k-feasibility/mmt"
    report = root / ".local/reports/bs4k8k-feasibility/mmt"
    build.mkdir(parents=True, exist_ok=True)
    report.mkdir(parents=True, exist_ok=True)
    (report / "result.json").unlink(missing_ok=True)
    records = []

    def run(name, command):
        try:
            result = subprocess.run([str(x) for x in command], cwd=root, timeout=120,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            output, exit_code = result.stdout, result.returncode
        except subprocess.TimeoutExpired as error:
            output, exit_code = (error.stdout or b"") + b"\nProbe command timed out after 120 seconds\n", 124
        (report / f"{name}.log").write_bytes(output)
        records.append({"name": name, "command": shlex.join([str(x) for x in command]),
                        "exit_code": exit_code, "timeout_seconds": 120,
                        "log_sha256": sha256(report / f"{name}.log")})
        (report / "commands.json").write_text(json.dumps(records, indent=2) + "\n")
        if exit_code:
            raise RuntimeError(f"{name} failed. See {report / (name + '.log')}")
        return output.decode()

    tlv, b62 = args.tlv_source.resolve(), args.b62_source.resolve()
    origins = {
        "libaribtlv": provenance(tlv, "91bafe32479141c660a334cc03aed1f9869a18a5"),
        "libaribcaption": provenance(b62, "e214c13a8566382335817ce87b6dfcb882012cd3"),
        "integration_source": {"path": str(args.integration_source.resolve()),
                               "sha256": sha256(args.integration_source),
                               "revision": subprocess.check_output(
                                   ["git", "-C", str(args.integration_source.resolve().parent),
                                    "rev-parse", "HEAD"], text=True, timeout=30).strip(),
                               "status": subprocess.check_output(
                                   ["git", "-C", str(args.integration_source.resolve().parent),
                                    "status", "--porcelain", "--", args.integration_source.name],
                                   text=True, timeout=30)},
        "probe_source_sha256": sha256(Path(__file__).with_suffix(".cpp")),
        "runner_sha256": sha256(Path(__file__)),
    }
    (report / "provenance.json").write_text(json.dumps(origins, indent=2) + "\n")
    run("toolchain", ["clang++", "--version"])
    run("cmake-version", ["cmake", "--version"])
    run("configure", ["cmake", "-S", tlv, "-B", build / "upstream", "-G", "Ninja",
                      "-DCMAKE_BUILD_TYPE=Debug", "-DBUILD_SHARED_LIBS=OFF", "-DBUILD_TESTING=ON"])
    run("build", ["cmake", "--build", build / "upstream", "-j", "6"])
    ctest_output = run("ctest", ["ctest", "--test-dir", build / "upstream",
                                "--output-on-failure", "--no-tests=error"])
    if len(re.findall(r"^\d+/5 Test #\d+: .*Passed", ctest_output, re.MULTILINE)) != 5:
        raise RuntimeError("Expected all five upstream CTest cases to pass")
    run("compile-integration", ["clang++", "-std=c++20", "-g", "-UNDEBUG",
                               "-I", tlv / "include", args.integration_source,
                               build / "upstream/libaribtlv.a", "-lz", "-o", build / "integration"])
    run("integration", [build / "integration"])
    probe = Path(__file__).with_suffix(".cpp")
    run("compile-probe", ["clang++", "-std=c++20", "-g", "-UNDEBUG", "-I", tlv / "include",
                          f'-DKIRINO_MMT_FIXTURE_SOURCE="{tlv / "tests/demuxer_tests.cpp"}"',
                          probe, build / "upstream/libaribtlv.a", "-lz", "-o", build / "probe"])
    mmt_result = json.loads(run("probe", [build / "probe"]))
    run("b62-configure", ["cmake", "-S", b62, "-B", build / "b62", "-G", "Ninja",
                          "-DCMAKE_BUILD_TYPE=Debug", "-DARIBCC_NO_RENDERER=ON",
                          "-DARIBCC_BUILD_TESTS=ON", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"])
    run("b62-build", ["cmake", "--build", build / "b62", "--target",
                      "test_b62", "test_b62_capi", "-j", "6"])
    run("b62-upstream-cpp", [build / "b62/test_b62"])
    run("b62-upstream-c", [build / "b62/test_b62_capi"])
    run("compile-b62-probe", ["clang++", "-std=c++20", "-g", "-UNDEBUG", "-DARIBCC_NO_RENDERER",
                              "-DKIRINO_B62_PROBE", "-I", b62 / "include", "-I", build / "b62/include",
                              f'-DKIRINO_B62_FIXTURE_SOURCE="{b62 / "test/b62/test.cpp"}"',
                              probe, build / "b62/libaribcaption.a", "-o", build / "b62-probe"])
    b62_result = json.loads(run("b62-probe", [build / "b62-probe"]))
    artifacts = {name: sha256(build / name) for name in
                 ["upstream/libaribtlv.a", "integration", "probe", "b62/libaribcaption.a",
                  "b62/test_b62", "b62/test_b62_capi", "b62-probe"]}
    result = {"mmt": mmt_result, "b62": b62_result, "artifacts_sha256": artifacts,
              "command_count": len(records), "failed_commands": 0}
    (report / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
