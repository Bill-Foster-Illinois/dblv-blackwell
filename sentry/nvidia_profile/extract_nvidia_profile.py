#!/usr/bin/env python3
"""Write the Sentry's NVIDIA profiles from the source of NVIDIA's driver.

Usage:
    python3 extract_nvidia_profile.py --driver-dir PATH --out DIR

A profile is what a Sentry needs to talk to one kind of real GPU, taken from
the same place the driver takes it:

    l1.der, l2.der, l3.der   NVIDIA's three certificates that the driver puts
                             in front of the two the GPU sends: the root, then
                             one for the GPU family, then one for the chip.
    requester.der            Hopper only. The certificate the driver offers
                             when the GPU asks the host to prove who it is.
                             578 bytes of plain DER, sent as it is, not in
                             SPDM's certificate-chain format.
    requester.key.pem        Hopper only. The RSA-3072 private key the driver
                             signs with to prove it.

The two do not match. The certificate is a self-signed P-384 certificate that
expired in August 2024. The key is RSA. So the GPU cannot check the driver's
signature against the certificate: it must hold the RSA public key itself.
A Sentry must still offer exactly these bytes, because they enter the hash
that the signature covers.
    profile.txt              The chip, and whether it uses mutual authentication.

One folder is written for each chip the driver has all three certificates for.

None of this is secret, and none of it is kept in this repository: it is
NVIDIA's, and it is read fresh from the driver source each time. The private
key is in the driver's source code for anyone to read. Holding it proves
nothing about who the host is.

Needs only Python's standard library. Written against release 620.85.02, and
checked on 580.126.09 too.
"""

import argparse
import base64
import pathlib
import re
import struct
import sys
import zlib

GENERATED = "src/nvidia/generated"
NVOC = GENERATED + "/g_spdm_nvoc.c"
HOPPER_CERTS = "src/nvidia/src/kernel/gpu/spdm/arch/hopper/spdm_certs_gh100.c"
RSA_KEYS = "src/nvidia/arch/nvalloc/common/inc/spdm/rmspdmrsakeys.h"


class ExtractError(Exception):
    pass


# ---- the driver's compressed data files ----

def read_bindata(path):
    """Return the bytes stored in one of the driver's generated bindata files."""
    text = path.read_text(encoding="utf-8")
    size = re.search(r"// DATA SIZE \(bytes\): (\d+)", text)
    packed = re.search(r"// COMPRESSED SIZE \(bytes\): (\d+)", text)
    compressed = re.search(r"// COMPRESSION: (\w+)", text)
    body = re.search(r"_data\[\] =\s*\{(.*?)\};", text, flags=re.S)
    if not (size and compressed and body):
        raise ExtractError(f"{path.name}: not a bindata file this script understands")

    # Newer releases store 64-bit words, older ones bytes.
    words = [int(w, 16) for w in re.findall(r"0x([0-9a-fA-F]+)ULL", body.group(1))]
    if words:
        data = b"".join(struct.pack("<Q", w) for w in words)
    else:
        data = bytes(int(b, 16) for b in re.findall(r"0x([0-9a-fA-F]{2})\b", body.group(1)))
    size = int(size.group(1))

    if compressed.group(1) == "YES":
        data = data[: int(packed.group(1))]
        for window in (-15, 15, 31):        # raw deflate, zlib, gzip
            try:
                data = zlib.decompressobj(window).decompress(data)
                break
            except zlib.error:
                continue
        else:
            raise ExtractError(f"{path.name}: cannot decompress")
    data = data[:size]
    if len(data) != size:
        raise ExtractError(f"{path.name}: {len(data)} bytes, not the {size} the file announces")
    return data


def pem_to_der(pem, name):
    match = re.search(rb"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", pem, flags=re.S)
    if not match:
        raise ExtractError(f"{name}: no PEM certificate")
    der = base64.b64decode(b"".join(match.group(1).split()))
    if der_length(der) != len(der):
        raise ExtractError(f"{name}: the certificate's length does not match its bytes")
    return der


def der_length(der):
    """The length of the DER element at the start, including its header."""
    if len(der) < 2 or der[0] != 0x30:
        return -1
    if der[1] < 0x80:
        return 2 + der[1]
    count = der[1] & 0x7F
    return 2 + count + int.from_bytes(der[2:2 + count], "big")


# ---- which chip uses which certificate ----

def hal_map(nvoc, method):
    """{chip: implementation suffix} for one of the Spdm object's per-chip methods."""
    match = re.search(rf"// {method} -- halified.*?\n(.*?)\n    //", nvoc, flags=re.S)
    if not match:
        raise ExtractError(f"{method} not found in {NVOC}")
    result = {}
    for chips, suffix in re.findall(r"/\* ChipHal: ([A-Z0-9 |]+) \*/\s*\{\s*pThis->__\w+__ = &\w+?_(\w+);",
                                    match.group(1)):
        for chip in chips.split("|"):
            result[chip.strip()] = suffix
    return result


# ---- the requester's certificate and key ----

def c_bytes(text, name):
    match = re.search(rf"{re.escape(name)}\s*\[[^\]]*\]\s*=\s*\{{(.*?)\}};", text, flags=re.S)
    if not match:
        raise ExtractError(f"{name} not found")
    return bytes(int(b, 16) for b in re.findall(r"0x([0-9a-fA-F]{1,2})\b", match.group(1)))


def recover_primes(n, e, d):
    """Find p and q from n, e and d (the standard method; see NIST SP 800-56B, appendix C)."""
    k = d * e - 1
    t = 0
    while k % 2 == 0:
        k //= 2
        t += 1
    for g in range(2, 1000):
        y = pow(g, k, n)
        if y in (1, n - 1):
            continue
        for _ in range(t):
            x = pow(y, 2, n)
            if x == 1:
                p = __import__("math").gcd(y - 1, n)
                if 1 < p < n:
                    return max(p, n // p), min(p, n // p)
                break
            if x == n - 1:
                break
            y = x
    raise ExtractError("cannot factor the RSA modulus from n, e and d")


def der_integer(value):
    body = value.to_bytes(max(1, (value.bit_length() + 8) // 8), "big")
    return b"\x02" + der_size(len(body)) + body


def der_size(n):
    if n < 0x80:
        return bytes([n])
    body = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(body)]) + body


def rsa_private_key_pem(n, e, d):
    """A PKCS #1 RSA private key, in PEM, from n, e and d."""
    p, q = recover_primes(n, e, d)
    if p * q != n:
        raise ExtractError("the recovered primes do not multiply to n")
    fields = [0, n, e, d, p, q, d % (p - 1), d % (q - 1), pow(q, -1, p)]
    body = b"".join(der_integer(f) for f in fields)
    der = b"\x30" + der_size(len(body)) + body
    lines = base64.b64encode(der).decode()
    lines = "\n".join(lines[i:i + 64] for i in range(0, len(lines), 64))
    return f"-----BEGIN RSA PRIVATE KEY-----\n{lines}\n-----END RSA PRIVATE KEY-----\n"


def requester_key(driver):
    text = (driver / RSA_KEYS).read_text(encoding="utf-8")
    # The first block is the one the driver builds with (it is not built with mbedtls).
    plain = text.split("#else", 1)[0]
    n = int.from_bytes(c_bytes(plain, "g_rsa3k_modulus_mutual_authentication_prod"), "big")
    e = int.from_bytes(c_bytes(plain, "g_rsa3k_public_exponent_mutual_authentication_prod"), "big")
    d = int.from_bytes(c_bytes(plain, "g_rsa3k_private_exponent_mutual_authentication_prod"), "big")
    if n.bit_length() != 3072 or e != 65537:
        raise ExtractError(f"the requester key is not RSA-3072 with exponent 65537 ({n.bit_length()} bits, e={e})")
    # A signature made with d must open with e.
    if pow(pow(12345, d, n), e, n) != 12345:
        raise ExtractError("the requester's private exponent does not match its public one")
    return n, e, d


# ---- ----

def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--driver-dir", type=pathlib.Path, required=True)
    parser.add_argument("--out", type=pathlib.Path, required=True)
    args = parser.parse_args()
    driver = args.driver_dir

    try:
        nvoc = (driver / NVOC).read_text(encoding="utf-8")
        l2_of = hal_map(nvoc, "spdmGetBinArchiveIndividualL2Certificate")
        l3_of = hal_map(nvoc, "spdmGetBinArchiveIndividualL3Certificate")

        # Which implementation of spdmMutualAuthSupported returns true: read its body.
        header = (driver / GENERATED / "g_spdm_nvoc.h").read_text(encoding="utf-8")
        true_suffixes = set(re.findall(r"spdmMutualAuthSupported_(\w+)\(OBJGPU \*pGpu, struct Spdm \*pSpdm\)\s*\{\s*return NV_TRUE;",
                                       header))
        mutual = {chip for chip, suffix in hal_map(nvoc, "spdmMutualAuthSupported").items() if suffix in true_suffixes}

        l1 = pem_to_der(read_bindata(driver / GENERATED / "g_bindata_spdmGetBinArchiveL1Certificate_IMPL.c"), "L1")

        requester = c_bytes((driver / HOPPER_CERTS).read_text(encoding="utf-8"), "SPDM_REQ_ENCAP_CERTIFICATE_DER")
        if len(requester) != 578 or der_length(requester) != len(requester):
            raise ExtractError("the requester certificate's length does not match its bytes")
        n, e, d = requester_key(driver)
        holds_key = n.to_bytes(384, "big") in requester
        key_pem = rsa_private_key_pem(n, e, d)

        written = []
        for chip in sorted(set(l2_of) & set(l3_of)):
            l2_file = driver / GENERATED / f"g_bindata_spdmGetBinArchiveIndividualL2Certificate_{l2_of[chip]}.c"
            l3_file = driver / GENERATED / f"g_bindata_spdmGetBinArchiveIndividualL3Certificate_{l3_of[chip]}.c"
            if not (l2_file.is_file() and l3_file.is_file()):
                continue        # the driver has no certificate for this chip
            folder = args.out / chip
            folder.mkdir(parents=True, exist_ok=True)
            (folder / "l1.der").write_bytes(l1)
            (folder / "l2.der").write_bytes(pem_to_der(read_bindata(l2_file), f"L2 {l2_of[chip]}"))
            (folder / "l3.der").write_bytes(pem_to_der(read_bindata(l3_file), f"L3 {l3_of[chip]}"))
            for stale in ("requester.der", "requester.key.pem"):
                (folder / stale).unlink(missing_ok=True)
            if chip in mutual:
                (folder / "requester.der").write_bytes(requester)
                (folder / "requester.key.pem").write_text(key_pem)
            (folder / "profile.txt").write_text(
                f"chip {chip}\n"
                f"mutual_auth {'yes' if chip in mutual else 'no'}\n"
                f"l2 {l2_of[chip]}\n"
                f"l3 {l3_of[chip]}\n"
                f"source NVIDIA open-gpu-kernel-modules, {driver.resolve()}\n")
            written.append((chip, l2_of[chip], chip in mutual))
    except (ExtractError, OSError) as error:
        sys.exit(f"error: {error}")

    if not written:
        sys.exit("error: no chip has all three certificates in this driver tree")

    for chip, l2, mutual_auth in written:
        print(f"{chip:6}  L2 {l2:6}  mutual authentication {'yes' if mutual_auth else 'no'}")
    print(f"{len(written)} profiles in {args.out}")
    print(f"requester certificate: {len(requester)} bytes; "
          f"{'it holds' if holds_key else 'it does NOT hold'} the RSA key the driver signs with")


if __name__ == "__main__":
    main()
