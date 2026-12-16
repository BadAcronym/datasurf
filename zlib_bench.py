#!/usr/bin/env python3

import re
import sys
import time
import zlib
from pathlib import Path

ITERATIONS = 51_200

def readSmallTest():
    source = Path("src/datasurf_test.c").read_text(encoding="utf-8")

    match = re.search(
        r"\bbigDcodeZlib\s*\[\s*\]\s*=\s*\{([^}]*)\}",
        source,
        re.DOTALL,
    )
    if not match:
        raise ValueError(f"Could not find bigDcodeZlib[] in {c_source_path}")

    hexBytes = re.findall(r"\b0x([0-9a-fA-F]{1,2})\b", match.group(1))

    return bytes(int(value, 16) for value in hexBytes)

def printResult(label, elapsedNS, bytesWritten):
    elapsedMS      = elapsedNS    / 1_000_000.0
    elapsedSeconds = elapsedNS    / 1_000_000_000.0
    throughput     = bytesWritten / elapsedSeconds / 1_000_000.0

    print(
        f"{label} took {elapsedMS:7.2f} ms. "
        f"Throughput: {throughput:8.2f} MB/s"
    )

def benchmarkSmall(data):
    start = time.perf_counter_ns()

    for _ in range(ITERATIONS):
        output = zlib.decompress(data)

    elapsedNS  = time.perf_counter_ns() - start
    totalBytes = len(output) * ITERATIONS

    printResult(
        "small Objects (times 51k) ",
        elapsedNS,
        totalBytes,
    )

def benchmarkFile(path, label):
    path = Path(path)
    if not path.is_file():
        return

    compressed_data = path.read_bytes()

    start     = time.perf_counter_ns()
    output    = zlib.decompress(compressed_data)
    elapsedNS = time.perf_counter_ns() - start

    printResult(label, elapsedNS, len(output))

def main():
    smallData = readSmallTest()
    benchmarkSmall(smallData)

    benchmarkFile(
        "assets/hugeRAW.zlib",
        "huge Object (uncompressed)",
    )
    benchmarkFile(
        "assets/hugePNG.zlib",
        "huge Object (high entropy)",
    )
    benchmarkFile(
        "assets/hugeBMP.zlib",
        "huge Object (low entropy) ",
    )
    benchmarkFile(
        "assets/hugePack.zlib",
        "huge Object (git packfile)",
    )

    return 0

if __name__ == "__main__":
    raise SystemExit(main())
