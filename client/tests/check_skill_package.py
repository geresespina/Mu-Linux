#!/usr/bin/env python3
"""Train 148 packaging guard — Keeper Call All (76) tooltip + Beast 5 atlas.

Run against a client Data tree (repo bin tree or an assembled package)
BEFORE shipping. Fails (exit 1) if:

  * Data/Local/skill.bmd is not exactly 5124 bytes (128 records x 0x28
    BuxConvert-XOR + 4-byte trailing checksum),
  * any skill record 57..86 decodes to an empty name — record 77 is the
    single exception: it is empty BY DESIGN (excised form) and must stay
    empty. (Regression: record 76 shipped empty in pre-Train 144 package
    copies, so the skill showed no name/tooltip in-game even though the
    repo table was correct.)
  * Data/Interface/BijuPowers.jpg or .ozj is missing, the pair differ, or
    their sha256 is not the verified corrected atlas. (Regression: every
    shipped package omitted the atlas, so bitmap 0x102 never loaded and
    the Beast 5 skill icon fell back to a flask/item texture.)

Usage: check_skill_package.py [DATA_ROOT]
Default DATA_ROOT: <repo>/client/bin/Client/Data
"""

import hashlib
import os
import sys

RECORD_SIZE = 0x28
RECORD_COUNT = 128
EXPECTED_SIZE = RECORD_COUNT * RECORD_SIZE + 4
NAME_LEN = 32
BUX_KEY = (0xFC, 0xCF, 0xAB)
CHECK_FIRST, CHECK_LAST = 57, 86
EMPTY_BY_DESIGN = {77}
ATLAS_SHA256 = "e890cfea63c22588ea480b140c0dfa22b29aaf36ce13b1402eb37c54ef9577c4"


def decode_name(record: bytes) -> str:
    dec = bytes(b ^ BUX_KEY[i % 3] for i, b in enumerate(record))
    return dec[:NAME_LEN].split(b"\x00", 1)[0].decode("utf-8", "replace")


def main() -> int:
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    data_root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        repo, "bin", "Client", "Data")
    failures = []

    bmd_path = os.path.join(data_root, "Local", "skill.bmd")
    if not os.path.isfile(bmd_path):
        failures.append(f"missing: {bmd_path}")
    else:
        raw = open(bmd_path, "rb").read()
        if len(raw) != EXPECTED_SIZE:
            failures.append(
                f"skill.bmd size {len(raw)} != {EXPECTED_SIZE}")
        else:
            for idx in range(CHECK_FIRST, CHECK_LAST + 1):
                name = decode_name(raw[idx * RECORD_SIZE:(idx + 1) * RECORD_SIZE])
                if idx in EMPTY_BY_DESIGN:
                    if name:
                        failures.append(
                            f"record {idx} must be empty by design, got {name!r}")
                elif not name:
                    failures.append(f"record {idx} name is EMPTY")
            rec76 = decode_name(raw[76 * RECORD_SIZE:77 * RECORD_SIZE])
            print(f"record 76 name: {rec76!r}")

    atlas_hashes = {}
    for fname in ("BijuPowers.jpg", "BijuPowers.ozj"):
        path = os.path.join(data_root, "Interface", fname)
        if not os.path.isfile(path):
            failures.append(f"missing atlas file: {path}")
        else:
            atlas_hashes[fname] = hashlib.sha256(open(path, "rb").read()).hexdigest()
            if atlas_hashes[fname] != ATLAS_SHA256:
                failures.append(
                    f"{fname} sha256 {atlas_hashes[fname]} != {ATLAS_SHA256}")
    if len(set(atlas_hashes.values())) > 1:
        failures.append("BijuPowers.jpg and .ozj differ")

    if failures:
        print("FAIL — skill package guard:")
        for f in failures:
            print(f"  - {f}")
        return 1
    print(f"PASS — records {CHECK_FIRST}..{CHECK_LAST} filled "
          f"(77 empty by design), atlas pair present @ {ATLAS_SHA256[:12]}…")
    return 0


if __name__ == "__main__":
    sys.exit(main())
