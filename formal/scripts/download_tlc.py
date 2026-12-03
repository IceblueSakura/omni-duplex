#!/usr/bin/env python3
"""Download the pinned official TLC distribution, verifying its SHA-256."""

import argparse
import hashlib
import os
from pathlib import Path
import sys
import tempfile
import urllib.request


TLC_RELEASE = "v1.7.4"
TLC_VERSION = "2.19"
TLC_URL = (
    "https://github.com/tlaplus/tlaplus/releases/download/"
    + TLC_RELEASE
    + "/tla2tools.jar"
)
TLC_SHA256 = "936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88"
PROJECT_ROOT = Path(__file__).resolve().parents[1]


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--output", type=Path, default=PROJECT_ROOT / ".tools" / "tla2tools.jar",
        help="destination (default: project .tools/tla2tools.jar)",
    )
    parser.add_argument("--timeout", type=float, default=60.0,
                        help="network timeout in seconds (default: 60)")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    destination = args.output.expanduser().resolve()
    try:
        if destination.is_file() and sha256(destination) == TLC_SHA256:
            print(f"Verified existing TLC {TLC_VERSION}: {destination}")
            return 0
        destination.parent.mkdir(parents=True, exist_ok=True)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(
                dir=destination.parent, prefix=".tla2tools-", suffix=".download",
                delete=False,
            ) as output:
                temporary = Path(output.name)
                request = urllib.request.Request(
                    TLC_URL, headers={"User-Agent": "omni-duplex-tla-verifier/2"}
                )
                print(f"Downloading pinned release {TLC_RELEASE}: {TLC_URL}")
                with urllib.request.urlopen(request, timeout=args.timeout) as response:
                    for block in iter(lambda: response.read(1024 * 1024), b""):
                        output.write(block)
            actual = sha256(temporary)
            if actual != TLC_SHA256:
                raise ValueError(
                    f"SHA-256 mismatch: expected {TLC_SHA256}, received {actual}; "
                    "the destination was not replaced"
                )
            os.replace(temporary, destination)
            print(f"Verified TLC {TLC_VERSION}: {destination}")
            print(f"SHA-256: {TLC_SHA256}")
            return 0
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)
    except (OSError, ValueError) as error:
        print(f"Download failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
