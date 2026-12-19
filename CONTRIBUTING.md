# Contributing

Thank you for your interest. This is a small research project, and help of every size is welcome.

## Good ways to help

- **Reproduce it.** Run the guide on your own machines and tell us what you measured, even if it matches. Open an issue with the "Reproduction report" template.
- **Try other hardware.** Hopper (H100), B200, B300, other clouds, bare metal, InfiniBand. The code has paths for some of these that have never run on a GPU.
- **Find mistakes.** In the code, the measurements, or the reasoning about what a round trip proves. Corrections are as valuable as new features.
- **Improve the guide.** If a step was unclear or failed on a clean machine, a pull request that fixes the text is very welcome.

## Before you open a pull request

1. Run the tests that need no GPU (see [docs/03-no-gpu.md](docs/03-no-gpu.md)). The CI runs the same ones.
2. If you change anything that is applied to NVIDIA's driver (`semaphore-gate/uvm_dblv_gate_test.c`, `semaphore-gate/uvm_dblv_gate_ioctl.h`, `semaphore-gate/apply_to_driver.py`, `spdm-relay/driver/`, `spdm-relay/apply_to_driver.py`), check that releases 580, 595 and 620 still compile (see [docs/02-build.md](docs/02-build.md)).
3. If you report new measurements, give the hardware, the driver release, the clocks, how many rounds, and the fastest, 5% and median times.
4. Keep the style of the existing documents: short, plain sentences, small tables for numbers.

## Never commit

- NVIDIA's code or keys. The scripts fetch the driver and extract what they need at build time.
- Session keys, key files, or certificates taken from a real device.
- Addresses, account names, or other details of your own machines.

## Code of conduct

Be kind and assume good faith. Criticism of ideas and code is welcome; criticism of people is not.
