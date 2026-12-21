# The Sentry's side of the session

This folder holds four parts of a Sentry that can be built and tested with no GPU, the Sentry's half of the doorbell test's nonce, and its end of live rounds.

- **The key schedule.** The keys NVIDIA's driver derives after its SPDM session with the GPU. The Sentry must derive the same ones.
- **The SPDM requester.** The code that opens the session, so that the Sentry holds the session secret and the host does not.
- **NVIDIA's framing.** The form in which the driver hands each SPDM message to the GPU. The Sentry must produce the same bytes, for a relay in the host to pass on.
- **Real-GPU profiles.** What the Sentry needs to know about one kind of NVIDIA GPU: NVIDIA's root and intermediate certificates, and on Hopper the identity the driver presents. Read from the driver source at build time.

All of it was written from the open source of NVIDIA's driver, release 620.85.02. Since then the Sentry has run a real GPU's session through `../spdm-relay`, and sealed nonces that the GPU opened: see "What has been checked".

## Files

| File | Role |
|---|---|
| `nv_keys.c`, `nv_keys.h` | The key schedule. No dependencies. It carries its own SHA-256. Also builds a key package. |
| `nv_key_package.h` | The layout of a key package: every key the host's driver needs but one (`../spdm-relay`, "Every key but one"). Shared with the relay program and the driver. |
| `check_keys/` | Compiles NVIDIA's own derivation functions and compares their output with `nv_keys.c`. A second build adds the relay's key-package hooks to them, and checks the keys they give from a package. |
| `sentry_spdm.c`, `sentry_spdm.h` | The SPDM requester, on DMTF libspdm 3.5.0, with the driver's settings. |
| `nv_framing.c`, `nv_framing.h` | NVIDIA's framing, in both directions. |
| `transport_nv.c`, `transport_nv.h` | Sends frames down a link to a relay, and at the end the Sentry's last word: the key the host is to have, a key package, or none. |
| `nv_link.c`, `nv_link.h` | The link itself, over TCP. Plain C. The relay program in `../spdm-relay` and the mock GPU use it too. |
| `check_framing/` | Compiles NVIDIA's own framing functions and frames every message with both. |
| `mock_gpu.c` | A responder set up as the driver requires a GPU to be, speaking NVIDIA's framing. With `--gpu`, shaped like a real GPU. |
| `nv_profile.c`, `nv_profile.h` | Loads a profile, and checks a GPU's chain against it as the driver assembles it. |
| `nvidia_profile/extract_nvidia_profile.py` | Writes NVIDIA's profiles, one per chip, from the driver source. Nothing of NVIDIA's is kept in this repository. |
| `nvidia_profile/make_test_profiles.sh` | Writes test profiles of the same shape, with keys made for the purpose, and matching folders for the mock GPU. |
| `check_capture.c` | Reads a captured session and checks the GPU's chain against a profile, offline. |
| `transport_emu.c`, `transport_emu.h` | Carries the messages to DMTF's responder emulator instead. |
| `sentry_walk.c`, `test_support.c` | One whole session, step by step, shared by the two test programs. |
| `sentry_nv_test.c`, `sentry_emu_test.c` | The test programs: against the mock GPU, and against DMTF's emulator. |
| `dblv_nonce.c` | The Sentry's half of the nonce for `../semaphore-gate`: finds which channel's keys the rounds use, seals nonces for the channel's next IVs, and checks the GPU's answers. Blackwell only. `dblv_nonce self-test` runs it against a simulated driver and GPU. |
| `dblv_live.c` | The Sentry's end of live rounds (`../semaphore-gate`, "Live rounds"): for each round the host posts, it seals a fresh nonce for the IV named, only if that IV is after the last, sends it, times the GPU's answer back, and checks it. With `--rdma`, in the build `dblv_live_rdma`, it writes the nonce straight into the host's mailbox by RDMA, and spins on its own memory for the host's writes. With `--shared` as well, that memory is shared pages from `../semaphore-gate/shmem/dblv_shmem.ko`, which a card can write in a confidential VM. With `--warmup N`, it first sends N RDMA reads of the host's mailbox, each waited for, to wake the path after an idle gap; they are outside the time measured. `--warmup-delay-us N` waits that long between the reads and the nonce, to measure how long a warm path stays warm. `--card-times` has both cards stamp the nonce's and the answer's writes, to split the round trip; see `../semaphore-gate`, "Between two machines". With `--pull`, the host sends nothing: the Sentry reads the ready from the mailbox, writes the nonce, and polls for the answer with RDMA reads, several in flight, stopping its clock at the first answer that opens. That works with the host in a confidential VM, whose card cannot write the RDMA library's queues; see `../semaphore-gate`, "Pull mode". `--pull-connections 2` doubles the reads in flight, and `--pull-stamps` adds the Sentry card's own stamps. Over UDP, `--hw-stamps INTERFACE` reads the card's port stamps of the nonce leaving and the answer arriving, so the round trip leaves out the Sentry's own software. With `--plain` in place of the key and channel, for the host's plain doorbell (step 4, no Confidential Computing): no keys, the nonce sent in the clear, and an answer checks if it is the nonce. For timing only. `build.sh` builds `dblv_live_rdma` where the RDMA headers are installed, or unpacked under `~/dblv-build/rdma-dev/root`. |
| `build.sh` | Fetches and builds DMTF's emulator and library, then the programs above. |
| `run_nv_tests.sh` | Nineteen scenarios against the mock GPU. |
| `run_tests.sh` | Twelve scenarios against DMTF's emulator. |
| `run_profile_tests.sh` | NVIDIA's profiles, and twelve scenarios against the mock GPU in a real GPU's shape. |

## How to run

All of it needs Linux: Ubuntu 24.04, or the Ubuntu environment under WSL on Windows.

```bash
check_keys/run_check.sh
```

```bash
./build.sh
```

```bash
./run_nv_tests.sh
```

```bash
./run_tests.sh
```

```bash
./run_profile_tests.sh
```

- **`run_check.sh`** needs `gcc`, `python3` and `libssl-dev`. It fetches five source files of the driver from GitHub. Give it the path of a driver checkout to use that instead.
- **`build.sh`** needs `git`, `gcc`, `make`, `cmake`, `openssl` and `python3`. It builds under `~/dblv-build`, outside this repository. The first build takes a few minutes. It fetches two more source files of the driver, or reads them from a checkout named in `DRIVER_DIR`.
- **`dblv_nonce self-test`**, after `build.sh`, in `~/dblv-build/sentry`.
- **NVIDIA's profiles** need a whole checkout of the driver, named in `DRIVER_DIR`. `build.sh` writes them to `~/dblv-build/nvidia-profiles`, one folder per chip. Without a checkout it skips them.

## The key schedule

The driver takes the first 32 bytes of the SPDM export master secret. Call that the export master key. Every key is 32 bytes and comes from HKDF-Expand with SHA-256.

| Key | How it is derived |
|---|---|
| A key named by a label | HKDF-Expand(export master key, label). Labels look like `Lce02_h2d_kernel` and `cpu_gsp_locked_rpc`. |
| The same key after rotation | HKDF-Expand(SHA-256(key), label). |
| First channel seed | HKDF-Expand(export master key, `ce_channel`). |
| A channel's host-to-GPU key | HKDF-Expand(seed, `update_key1`). |
| A channel's GPU-to-host key | HKDF-Expand(seed, `update_key2`). |
| The next seed | HKDF-Expand(seed, `update_keyseeed`). The third "e" is the driver's. |

- **Hopper** uses labelled keys for everything. One key pair serves every channel on a copy engine.
- **Blackwell** uses labelled keys for the GSP and SEC2, and the seed chain for copy-engine channels. Each new copy-engine channel takes a key pair from the seed, and the seed moves on.

Two consequences for the design:

- **Order matters on Blackwell.** A channel's keys depend on how many copy-engine channels were made before it. The Sentry and the host must agree on that count.
- **A seed gives every later key and no earlier one.** So the Sentry can give the host the keys of the channels before the DBLV channel one by one, and the seed after it, and keep back what it chooses of the DBLV channel's own two keys.

That is the key package (`nv_key_package.h`), with `sentry_nv_test --withhold-channel W`. It keeps back channel W's host-to-GPU key, the one the Sentry seals its nonces with. The host keeps that channel's GPU-to-host key: its driver needs it to read its own progress reports on the channel. Without the host-to-GPU key the host cannot open a nonce, so it cannot answer without the GPU. See `../spdm-relay`, "Every key but one".

`dblv_nonce` puts the schedule to use. With a withheld key, `dblv_nonce prepare-fresh` seals nonces for channel W from its first IV, with no run to find the channel from, since the host cannot seal for it; and `dblv_nonce probe` reads probe rounds (`../semaphore-gate`, `--probe`) to check, before any nonce, that the rounds run on channel W and that the host's key for it is not the real one. It reads the export master key from the file `sentry_nv_test --key-out` writes, a test-only step: a real Sentry would keep the key in one process. From a doorbell run's records (`dblv_gate --crypto-out`) it finds the channel's place in the seed chain, by trying each channel's keys until one opens the test's own nonce and the GPU's answer. It then seals nonces for the channel's next IVs, and afterwards checks the GPU's answers to them. See `../semaphore-gate`, "The Sentry's nonces".

## The SPDM requester

It offers what the driver offers and accepts what the driver accepts.

| Setting | Value |
|---|---|
| SPDM version | 1.1 or 1.2 |
| Hash, and measurement hash | SHA-384 |
| GPU's signature | ECDSA P-384 |
| Key exchange | ECDHE secp384r1 |
| Session cipher | AES-256-GCM |
| Requester's signature, when asked | RSA-PSS 3072 |
| Responder capabilities | Exactly the ten the driver requires |
| Responder's CT exponent | 31 |

It differs from the driver in one way. The driver does not check the GPU's certificate chain, and leaves that to a remote verifier. The Sentry is the verifier, so it checks the chain: against a root it is given, or against a profile.

## Real-GPU profiles

A real GPU sends only the last two certificates of its chain. The driver puts three of NVIDIA's in front of them and checks the five together (`spdmBuildCertChainDer_IMPL`). A profile holds those three, so the Sentry can do the same.

| File | What it is |
|---|---|
| `l1.der` | NVIDIA Device Identity CA. One root for every chip. |
| `l2.der` | The family certificate: GH100, GB100, GB20X or GR1XX. |
| `l3.der` | The chip's provisioner certificate. |
| `requester.der`, `requester.key.pem` | Hopper only: the identity the driver presents when the GPU asks. |
| `profile.txt` | The chip, and whether it uses mutual authentication. |

`build.sh` writes twelve: GH100, nine Blackwell chips, and two Rubin chips. Run the Sentry with `sentry_nv_test --profile ~/dblv-build/nvidia-profiles/GB100`, for example.

**Found in the driver source while writing them:**

- **Only Hopper uses mutual authentication.** The driver asks for it on GH100 alone. A Blackwell profile has no requester identity.
- **Hopper's requester certificate does not hold the driver's key.** The driver offers a 578-byte, self-signed P-384 certificate that expired in August 2024. It signs with an RSA-3072 key. So the GPU cannot check the signature against the certificate. It must hold the RSA public key itself. The Sentry copies the driver exactly: the same bytes, sent as plain DER where SPDM expects a certificate chain, and the same key.
- **The driver's libspdm is DMTF's 3.5.0, with four small changes.** Extra message logging, two compiler fixes, and one parsing fix taken from a later DMTF release. That fix concerns opaque-data elements that carry a vendor ID. The version-selection element in a key exchange carries none. So the Sentry, built on DMTF's 3.5.0, sends and accepts the same bytes.

**The mock GPU in a real GPU's shape.** With `--gpu`, it sends a two-certificate chain under a test root. In Hopper's shape it asks for mutual authentication and expects the driver's odd certificate. DMTF's responder cannot read a plain certificate where it expects a chain. So one DMTF source file is compiled for the mock with one call renamed, and the mock supplies the requester's key itself. How NVIDIA's firmware does this is not known.

## NVIDIA's framing

The driver puts each message in a buffer it shares with the GPU, behind a 12-byte header. The GPU puts its answer in the same buffer.

| Bytes | Field | Value |
|---|---|---|
| 0 to 3 | Type | 0 plain SPDM, 1 secured SPDM, 2 secured application message |
| 4 to 7 | Size of what follows | In bytes |
| 8 to 11 | Version | 0x10 |

- **Little-endian**, and no frame longer than the buffer: 0x1200 bytes on Hopper and Blackwell.
- **A secured message carries no sequence number and no padding.** Standard SPDM transports carry a sequence number. Both ends still count messages, and the count goes into each message's nonce.
- **So the link must lose nothing.** A lost, repeated or reordered message breaks the session.

**The relay is small.** In the driver, one function carries a frame to the GPU and brings the answer back (`spdmMessageProcess_GH100`). A relay calls it with the Sentry's frame in place of the driver's. It needs no key and learns none. It is in `../spdm-relay`.

## What has been checked

- **The key schedule against NVIDIA's code.** `check_keys` cuts eight functions out of five files of the driver source and compiles them unchanged. OpenSSL supplies their HKDF. All 2,013 comparisons pass: 110 labelled keys, three rotations of each, and 64 channels in a row with the seed after each.
- **The requester against DMTF's emulator.** All twelve scenarios pass. In four the session completes. In eight the emulator is set up wrongly and the Sentry refuses.
- **The framing against the mock GPU.** In three scenarios the session completes: certificates, key exchange, signed measurements, heartbeat, an NVIDIA command, a key update, and the end of the session. Both ends then derive the same four keys.
- **Faulty frames are refused.** The mock GPU sends a wrong version, a wrong size, an unknown type, too many bytes, a changed bit, and a repeated message. The Sentry refuses each, and takes no key.
- **The framing against NVIDIA's code.** `check_framing` cuts NVIDIA's five framing functions out of the driver source and compiles them unchanged. Each message of a session is then framed by both, and each frame received is unwrapped by both. In the three whole sessions that is 54 messages sent and 54 received, with no difference. Both also refuse the same faulty frames.
- **The checks can fail.** With one label misspelled in `nv_keys.c`, 190 key comparisons fail. With a sequence number added to secured messages, the Sentry and the mock GPU still agree with each other, and only the comparison with NVIDIA's code fails. That comparison is the one that matters.
- **One flaw found and fixed along the way.** The Sentry at first accepted a certificate chain that led to the wrong root, because libspdm grades that failure as a warning. It now stops on anything but success.
- **Release 580.126.09 gives the same profiles.** Its certificates and requester key are byte for byte those of 620.85.02, for the ten chips both releases know. Its framing functions are identical. The extractor reads both releases' file layouts.
- **A real GPU's chain checks.** A capture from an RTX PRO 6000 Blackwell Server Edition (GB202), on Verda on December 11, 2026, held its certificate chain: 1,598 bytes, with two certificates of 659 and 887 bytes. `check_capture` accepted the chain against the GB202 profile. The same capture's frames were damaged by a flaw in the relay's capture, so `check_capture` failed it as a whole. With the flaw fixed, three captures from a second VM the same day passed in full: versions, capabilities, algorithms, key exchange and chain. The chain was then 1,599 bytes, the second certificate 888, as an ECDSA signature's length varies by a byte.
- **The Sentry ran a real GPU's session.** On Verda, late on December 11, 2026, through `../spdm-relay`: an RTX PRO 6000 Blackwell (GB202) in a confidential VM. SPDM 1.1; the GPU's chain of 1,598 bytes checked against the GB202 profile; the key exchange; the session open, with no mutual authentication offered. The Sentry then took the export master key, refused a second take, derived the keys it can now hold (the two copy-engine kernel keys and the first channel's key in each direction), and gave the host the export master key. The GPU started on it. The whole session took 7 frames each way and 0.15 seconds.
- **The GB202's boot firmware does not answer a request for measurements.** On the first try the Sentry asked for signed measurements after the key exchange. The GPU never answered, and the driver gave up after 60 seconds. With `--no-measurements --no-heartbeat`, as NVIDIA's driver itself does at boot, the session completed.
- **What the GB202 offers.** SPDM 1.0 and 1.1; ECDSA P-384 with SHA-384; the capabilities NVIDIA's driver requires; a heartbeat period of 4. It does not ask the host to prove who it is. Its firmware stops waiting for the session if the first frame comes more than 3 to 5 seconds late: see `../spdm-relay`.
- **NVIDIA's profiles check.** For all twelve chips, the root signs the family certificate, which signs the chip certificate. OpenSSL agrees, and so does the cryptography the Sentry itself uses. Hopper's requester key loads, and its private half matches its public half.
- **The Sentry in a real GPU's shape.** Against the mock GPU with test profiles, a whole session completes in Blackwell's shape, and in Hopper's under SPDM 1.1 and 1.2, and both ends derive the same keys. In Hopper's shape the Sentry offers the driver's certificate as plain DER and signs with the matching key. Every message was also framed by NVIDIA's own functions, with no difference.
- **What the Sentry refuses.** A profile with another root. A profile with another chip certificate. A GPU whose leaf was signed by the wrong identity certificate. A GPU that sends its leaf alone. NVIDIA's real Hopper and Blackwell profiles against the mock, whose chain is not NVIDIA's. In Hopper's shape, the mock refuses a Sentry that signs with another key, or offers another certificate.
- **The key schedule on a real GPU, and the Sentry's nonces.** On Verda, December 12, 2026, an RTX PRO 6000 Blackwell (GB202), driver 595.112.07. After the Sentry ran the GPU's session, `dblv_nonce find` placed the doorbell test's channel at 8 in the seed chain, in two sessions. Its keys opened the nonces the host's driver had sealed, and the GPU's answers. The GPU then opened 200,001 nonces that `dblv_nonce` sealed, and every answer opened with the Sentry's GPU-to-host key to the right nonce. So the seed chain, the labels `update_key1` and `update_key2`, the IV format and the zero IV mask are as the driver's source says, on the GPU's side too. An IV rotation reset the counter and kept the key. See `../semaphore-gate`, "The sixth check".
- **The key package, against NVIDIA's code.** `check_keys` builds a second time with the relay's three keystore hooks in NVIDIA's functions, added by the relay's own installer code. With no package, every comparison above still passes. With a package withholding channel 0, 1, 8 or 31, every GSP and SEC2 key the release labels and every channel's key pair comes out as `nv_keys.c` derives it, except the withheld host-to-GPU key, which is the filler; and after it the seed is the Sentry's. The withheld key, the export master key and every seed up to the withheld channel's are not in the package. Eight kinds of malformed package are refused. On releases 580.126.09, 595.112.07 and 620.85.02. (`check_keys` now also accepts release 580's per-channel function, which takes one more argument, and release 595's 109 labelled keys.)
- **The key package on a real GPU.** On Verda, December 12, 2026, an RTX PRO 6000 Blackwell (GB202), driver 595.112.07. The Sentry gave the host's driver a package withholding copy-engine channel 8's host-to-GPU key, and the GPU started. `dblv_nonce probe` confirmed that the gate test's rounds ran on channel 8 and that the host held only the filler. `dblv_nonce prepare-fresh` sealed nonces from IV counter 1, and all 200,001 rounds on them checked. See `../semaphore-gate`, "The seventh check".
- **Live rounds on a real GPU.** On Verda, December 12, 2026, with channel 8's host-to-GPU key withheld: `dblv_live`, a separate process on the GPU's VM, sealed a nonce for each IV the host posted, sent it over UDP on 127.0.0.1, and checked the answer. 122,000 rounds, all checked; 4.84 microseconds at the fastest from sending to receiving, with both ends busy-polling. See `../semaphore-gate`, "Live rounds". The same day, over software RDMA (`dblv_live_rdma`): 102,000 rounds, all checked; see "Over RDMA" there.
- **Live rounds from another machine.** On Verda, December 12, 2026, with channel 8's host-to-GPU key withheld: `dblv_live_rdma --pull` on a separate CPU VM timed the real GPU across the cloud's network, with the host's mailbox in shared pages; and `dblv_live` did the same over UDP, with `--hw-stamps`. 210,400 rounds, all checked; 16.77 microseconds at the fastest over RDMA. See `../semaphore-gate`, "The real GPU from another machine".
- **The scripts run a shorter sequence.** The scripts in `../scripts/gpu/` run fewer rounds than the recorded sessions above: 100,000 on the Sentry's nonces in session 2, and 100,001 strict and 20,000 live in session 3.
- **The Sentry's nonce, with no GPU.** `dblv_nonce self-test` passes, 36 checks: libspdm's AES-256-GCM gives the cipher text and tag of test case 14 of the GCM specification, and every command works against a simulated driver and GPU, including six faults it must catch. For a withheld key: probe records whose markers open with the channel's key and whose host seal opens only with the filler pass; asked about the wrong channel, the probe names the right one; a key not withheld is reported as such; and nonces for a fresh channel start at IV counter 1 and check. Separately, `run_nv_tests.sh` checks that the key file `--key-out` writes is 32 bytes, readable by its owner only, and gives the first channel's keys that the mock GPU holds.
- **The new checks can fail.** Five faults were put into copies of the code, one at a time: the chain's signatures not checked, its length field not checked, the requester identity left out, the wrong family certificate extracted, and a capture that drops its last line. Each made between one and eleven checks fail. The length field was caught only after a test for it was added.

## What has not been checked

- **Measurements from a real GPU.** Its boot firmware does not answer for them. Whether it does once the GPU has booted, through the driver's own path, has not been tried.
- **A real Hopper in a session.** Only the GB202 has run one. Hopper also asks the host to prove who it is.
- **The GPU's firmware.** Its key derivation and its side of the framing are not open source. They are assumed to match the driver's, since the two must agree for the stock driver to work. For one copy-engine channel's keys on the GB202 this is now seen: see "What has been checked".
- **The mock GPU is not NVIDIA's.** It is DMTF's responder with NVIDIA's settings. It shows that the Sentry's messages are well formed. It cannot show what NVIDIA's firmware does beyond what the driver's source reveals.
- **A Sentry's session across a network.** On the GPU, the Sentry has run the SPDM session only on the GPU's own VM, through `../spdm-relay`. Its live rounds have run from another machine: see "What has been checked". Across a network each frame takes longer, and how long the GPU waits between frames is not known.
- **A real Hopper's certificates.** The GB202's two certificates have been seen and checked: see "What has been checked". No real Hopper's have. The Sentry checks them with mbedtls, as libspdm's back end. mbedtls refuses a certificate with a critical extension it does not know. Whether Hopper's carry one is not known. A capture from the driver (`../spdm-relay`, `RmSpdmCapture=1`) answers this before any relay is tried.
- **The root-hash field.** SPDM puts a hash of the chain's root before the certificates. The mock puts the hash of its first certificate there. The GB202 put the same there, the hash of the GPU's first certificate (the Sentry's log of the December 11 session). What a real Hopper puts there is not known. The Sentry reports it and does not rely on it.
- **How the GPU checks the Hopper requester.** Whether it asks for the certificate by an encapsulated request, as the mock does, and how it finds the RSA key, are not known. A capture shows the first.
- **NVIDIA's measurements.** The tests use DMTF's samples. The limit on a certificate chain here is 4,096 bytes, the same as in NVIDIA's driver.
- **NVIDIA's commands.** The open source defines one command sent through the session, a wrapper for NVLink key management. The mock GPU answers it with NVIDIA's success code. What a real GPU answers is not known.
- **Heartbeats.** How often a real GPU must hear from the session's holder, and what it does when it does not, is not settled.
- **The IV masks.** The driver fetches a mask for each key's counter from the GPU. On Blackwell a copy-engine channel's mask is zero, by the driver's source, so for the nonce the Sentry needs none. For Hopper, and for the other keys, whether the Sentry needs them, and whether the host may see them, is not settled.

## Notes from the driver source

- **The requester's private key is public.** When a Hopper GPU asks the driver to prove who it is, the driver signs with an RSA key that is in the open source (`rmspdmrsakeys.h`). The Sentry uses the same key, read from the driver source at build time. The check therefore does not tie the session to the host. On Blackwell there is no such check.
- **The host needs one key on Blackwell, from release 620.** The driver checks a heartbeat from the GPU's SEC2 processor with a key from the schedule above, labelled `cpu_sec2_data_heartbeat`. If the check fails, the driver halts the GPU. So the Sentry must give the host that key. A labelled key reveals no other. Release 595 has no such key.
- **A proxy hook exists and is empty.** The driver has an `spdm_proxy` module whose one function returns "not supported".
- **No certificate check in the driver.** See above.

The test programs print key fingerprints, never keys. The one exception is `--show-secret`, which `run_tests.sh` uses to compare secrets with DMTF's emulator. The sample keys are public, so nothing printed there protects anything.
