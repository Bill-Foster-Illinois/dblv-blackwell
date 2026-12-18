# Stage 0. Build

Everything here runs on your own Ubuntu 24.04 machine, or WSL. No GPU.

## 0.1 Install the tools

```bash
git clone https://github.com/Bill-Foster-Illinois/dblv-blackwell.git
cd dblv-blackwell
sudo scripts/setup-ubuntu.sh --rdma --kernel-headers
```

`--rdma` adds the RDMA libraries, so that the RDMA versions of the Sentry and the runner build too. `--kernel-headers` adds a kernel's headers, for the driver compile in 0.3.

Everything the scripts build goes under `~/dblv-build`, outside the repository. Set `SENTRY_BUILD_DIR` to put it somewhere else.

## 0.2 Build the Sentry and the relay

```bash
sentry/build.sh
spdm-relay/build.sh
```

- **`sentry/build.sh`** fetches DMTF's spdm-emu and libspdm, release 3.5.0 (the libspdm release NVIDIA's driver carries), builds them with mbedtls, then builds the Sentry's programs into `~/dblv-build/sentry`: `sentry_nv_test` (the Sentry's SPDM session), `dblv_nonce` (sealing and checking nonces), `dblv_live` and `dblv_live_rdma` (live rounds), `check_capture`, the mock GPU, and test programs. The first build takes a few minutes.
- **NVIDIA's chip profiles** (each chip's root certificates, taken from the driver source) are written to `~/dblv-build/nvidia-profiles/` when `DRIVER_DIR` names a checkout of the driver: `DRIVER_DIR=~/dblv-build/ogkm-595.112.07 sentry/build.sh`. Step 0.3 makes such a checkout.
- **`spdm-relay/build.sh`** builds the relay program, `spdm_relayd`, and a harness that runs the relay's driver code in an ordinary program.

## 0.3 Patch and compile NVIDIA's driver

```bash
scripts/check-driver-compiles.sh
```

For each of releases 580.126.09, 595.112.07 and 620.85.02 it fetches NVIDIA's [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules), applies two patches, and compiles the whole driver against your kernel's headers. It loads nothing.

| Patch | Applied by | What it adds |
|---|---|---|
| The relay | `spdm-relay/apply_to_driver.py` | `/dev/nvidia-spdm-relay`, so a Sentry runs the GPU's SPDM session; the hooks that take a key package; the capture and delay modes |
| The gate test | `semaphore-gate/apply_to_driver.py` | The round itself, as a built-in test of `nvidia-uvm`, and a hook that holds back one push's doorbell |

Each installer checks the driver source first, and writes nothing if the source differs from what it expects. **Pass:** each release compiles, with no warning in our files.

On the GPU VM itself you'll build the same driver for its running kernel, with `spdm-relay/build_driver.sh` (stage 3).

## If something fails

- **`cmake: command not found`:** install it (`sudo apt install cmake`), or let `scripts/run-no-gpu-tests.sh` fetch one from PyPI into the build folder.
- **`no kernel headers`:** run `sudo scripts/setup-ubuntu.sh --kernel-headers`. Under WSL, the running kernel is Microsoft's, so the script uses Ubuntu's generic headers instead, which is fine for a compile check.
- **A patch does not apply:** you have a release other than the three above. The installers say what they expected to find.

Next: [stage 1, no GPU](03-no-gpu.md).
