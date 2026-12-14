#!/usr/bin/env python3
"""Program the IKG identity image over SWD, read back the IKG identity public key and have the
device sign a challenge with it.

The result block is at the start of RAM, which is the same address on every nRF54L SoC.
"""

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
import time

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import Prehashed, encode_dss_signature

RESULT_ADDR = 0x20000000
# magic, seed, status, public_key, reserved, hardware_id, request, challenge, sign_status,
# signature, done
RESULT_FMT = "<Iii65s3x16sI16si64sI"
RESULT_SIZE = struct.calcsize(RESULT_FMT)
REQUEST_OFFSET = 96
CHALLENGE_OFFSET = 100
CHALLENGE_SIZE = 16

RESULT_MAGIC = 0x4B474B49
REQUEST_MAGIC = 0x51474B49
DONE_MAGIC = 0x44474B49

SIGN_PREFIX = b"infuse-ikg-provision-v1"


def nrfutil(args: list[str], snr: int | None) -> list[dict]:
    cmd = ["nrfutil", "--json", "--skip-overhead", "device"] + args
    if snr is not None:
        cmd += ["--serial-number", str(snr)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit(f"nrfutil {args[0]} failed:\n{proc.stdout}{proc.stderr}")
    return [json.loads(line) for line in proc.stdout.splitlines() if line]


def write_word(address: int, value: int, snr: int | None) -> None:
    nrfutil(["write", "--address", hex(address), "--value", hex(value), "--direct"], snr)


def read_result(snr: int | None) -> tuple:
    out = nrfutil(["read", "--address", hex(RESULT_ADDR), "--bytes", str(RESULT_SIZE), "--direct"], snr)
    data = bytes(out[0]["devices"][0]["memoryData"][0]["values"])
    return struct.unpack(RESULT_FMT, data[:RESULT_SIZE])


def wait_result(snr: int | None, index: int, magic: int, what: str) -> tuple:
    for _ in range(20):
        result = read_result(snr)
        if result[index] == magic:
            return result
        time.sleep(0.25)
    sys.exit(f"Timed out waiting for {what}")


def verify(public_key: bytes, hardware_id: bytes, challenge: bytes, signature: bytes) -> bool:
    key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), public_key)
    digest = hashlib.sha256(SIGN_PREFIX + hardware_id + challenge).digest()
    der = encode_dss_signature(int.from_bytes(signature[:32], "big"), int.from_bytes(signature[32:], "big"))
    try:
        key.verify(der, digest, ec.ECDSA(Prehashed(hashes.SHA256())))
    except InvalidSignature:
        return False
    return True


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("hex", help="IKG identity image (zephyr.hex)")
    parser.add_argument("--snr", type=int, help="J-Link serial number")
    parser.add_argument(
        "--challenge",
        type=bytes.fromhex,
        help=f"{CHALLENGE_SIZE} byte challenge as hex (default: random)",
    )
    args = parser.parse_args()

    challenge = args.challenge if args.challenge is not None else os.urandom(CHALLENGE_SIZE)
    if len(challenge) != CHALLENGE_SIZE:
        sys.exit(f"Challenge must be {CHALLENGE_SIZE} bytes")

    # Only erase what the image covers: UICR provisioning data and KMU must survive
    nrfutil(
        [
            "program",
            "--firmware",
            args.hex,
            "--options",
            "chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,reset=RESET_NONE",
        ],
        args.snr,
    )
    # RAM is retained across resets, clear any result from a previous run
    write_word(RESULT_ADDR, 0, args.snr)
    nrfutil(["reset"], args.snr)

    _, seed, status, public_key, hardware_id, *_ = wait_result(args.snr, 0, RESULT_MAGIC, "identity")
    if status != 0:
        sys.exit(f"Identity image failed: seed {seed}, status {status}")
    if seed == 1:
        print("IKG seed generated", file=sys.stderr)

    # Challenge first, then the request word that the device waits on
    for offset in range(0, CHALLENGE_SIZE, 4):
        word = int.from_bytes(challenge[offset : offset + 4], "little")
        write_word(RESULT_ADDR + CHALLENGE_OFFSET + offset, word, args.snr)
    write_word(RESULT_ADDR + REQUEST_OFFSET, REQUEST_MAGIC, args.snr)

    result = wait_result(args.snr, 9, DONE_MAGIC, "challenge signature")
    sign_status, signature = result[7], result[8]
    if sign_status != 0:
        sys.exit(f"Challenge signing failed: {sign_status}")
    if result[6] != challenge:
        sys.exit("Challenge read back does not match")
    if not verify(public_key, hardware_id, challenge, signature):
        sys.exit("Challenge signature does not verify against the public key")

    print(
        json.dumps(
            {
                "public_key": public_key.hex(),
                "hardware_id": hardware_id.hex(),
                "challenge": challenge.hex(),
                "signature": signature.hex(),
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
