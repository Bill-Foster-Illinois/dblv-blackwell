# Stage 1. No GPU: the logic

These tests check every piece that can be checked without a GPU: that the Sentry derives the same keys as NVIDIA's own code, that it speaks SPDM, that the relay chain carries a session and a key package, and that the round's logic holds against a simulated GPU. They cost nothing, and they are what the CI runs on every change.

Run them all, in order:

```bash
scripts/run-no-gpu-tests.sh
```

It stops at the first failure. The first run takes 10 to 30 minutes, mostly building libspdm. Or run each step by hand, as below.

## 1.1 The Sentry's keys match NVIDIA's

```bash
DRIVER_VERSION=595.112.07 sentry/check_keys/run_check.sh
```

`check_keys` fetches five source files of NVIDIA's driver, cuts out its key-derivation functions, and compiles them **unchanged** beside the Sentry's own `nv_keys.c`. Both then derive every labelled key and 64 channels' key pairs, and the results are compared. It runs a second time with the relay's key-package hooks added to NVIDIA's functions: a package that withholds one channel's host-to-GPU key must give every other key exactly as before, and the filler in place of the withheld one.

**Pass:** about 2,010 comparisons without the hooks and 2,380 with them, none failed, for each of releases 580, 595 and 620.

## 1.2 The Sentry speaks SPDM

```bash
sentry/build.sh            # if not done in stage 0
sentry/run_tests.sh        # against DMTF's emulator
sentry/run_nv_tests.sh     # NVIDIA's framing, the mock GPU, and NVIDIA's own framing functions
sentry/run_profile_tests.sh
~/dblv-build/sentry/dblv_nonce self-test
```

| Test | What it shows |
|---|---|
| `run_tests.sh` | The requester completes a session with DMTF's emulator in four scenarios, and refuses it in eight where the emulator is set up wrongly |
| `run_nv_tests.sh` | Against a mock GPU in NVIDIA's framing: whole sessions, keys agreed, six kinds of faulty frame refused; every frame also framed by NVIDIA's own functions, compiled unchanged, with no difference |
| `run_profile_tests.sh` | NVIDIA's chip profiles check, and the Sentry refuses a GPU whose chain leads to another root |
| `dblv_nonce self-test` | AES-256-GCM against the specification's test case, sealing and checking nonces, the probe for a withheld key, and six faults it must catch |

**Pass:** every script ends with "all scenarios passed" or "all checks passed". Some tests print `FAIL` on purpose, for a damaged answer that must fail; what counts is the last line.

## 1.3 The relay chain

```bash
spdm-relay/build.sh
spdm-relay/run_relay_tests.sh
```

The Sentry, the relay program and a mock GPU run together, with the relay's driver code compiled into an ordinary program. Five scenarios with the relay program alone, and eight with the driver files in the chain, including a key package withholding channel 8. **Pass:** every check passes (about 140), and the driver ends up holding exactly the key the Sentry sent.

## 1.4 The gate test, against a simulated GPU

```bash
bash semaphore-gate/sim/run_sim.sh
```

The test that runs inside NVIDIA's driver on a real GPU (`uvm_dblv_gate_test.c`) is compiled unchanged against a simulated GPU and driver. The scenarios cover good rounds, a doorbell the driver rings anyway, a nonce that arrives late or never, a damaged answer, strict mode, live rounds. **Pass:** all scenarios passed.

## 1.5 Live rounds against the simulated GPU

```bash
bash semaphore-gate/sim/run_live.sh
```

The Sentry (`dblv_live`) and the simulated GPU run as separate programs, talking UDP on this machine: the Sentry seals each nonce for the IV the host posts, sends it, and checks the answer. It also checks that with the wrong key no answer checks and the host stops at the first round, and that a host with no Sentry gives up before queuing any round. **Pass:** all checks passed.

Over RDMA, `semaphore-gate/sim/run_live_rdma.sh` does the same with Linux's software RDMA. It needs root and the `rdma_rxe` module, so it does not run under WSL or in the CI.

## What stage 1 does not show

That a real GPU behaves as the simulator does, that its firmware accepts a Sentry's session, and how fast any of it is. That takes [stage 3](05-gpu-session.md). Next: [stage 2, the network](04-network-two-cpu-vms.md).
