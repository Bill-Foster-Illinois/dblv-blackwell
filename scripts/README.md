# Scripts

| Script | Runs on | Stage | What it does |
|---|---|---|---|
| `setup-ubuntu.sh` | your machine, with sudo | 0 | Installs the tools |
| `check-driver-compiles.sh` | your machine | 0 | Patches and compiles NVIDIA's driver, releases 580, 595 and 620 |
| `run-no-gpu-tests.sh` | your machine | 1 | Every test that needs no GPU |
| `build-sim-live.sh` | your machine | 2 | Builds the simulated GPU's host side, with RDMA |
| `cpu-vms/setup-vm.sh` | each CPU VM | 2 | Installs the RDMA driver and tools |
| `cpu-vms/run-network-tests.sh` | your machine | 2 | perftest, live rounds, idle gaps, bursts, UDP with port stamps |
| `gpu/prepare-vm.sh` | the GPU VM | 3 | Builds the patched driver, the Sentry, the runners; holds NVIDIA's driver back |
| `gpu/session1-capture.sh` | the GPU VM | 3, restart 1 | The driver's own session, captured; the Sentry checks the GPU's certificates |
| `gpu/session2-relay-and-floor.sh` | the GPU VM | 3, restart 2 | The Sentry runs the session; the GPU's floor; the Sentry's nonces |
| `gpu/session3-withheld-key.sh` | the GPU VM | 3, restart 3 | A key withheld; the probe; strict rounds; live rounds; shared pages |
| `run-remote-rounds.sh` | your machine | 4 | The real GPU, timed from another machine, over UDP and RDMA |
| `summarize.sh` | anywhere | any | Fastest, 5% and median of a Sentry's record |

The scripts that run from your machine read `scripts/config.sh`: copy `config.example.sh` and fill in your VMs' addresses and your SSH key. That file is ignored by git.

On the GPU VM, put the repository at `/root/dblv-blackwell` (`git clone`, or copy it over) and run the `gpu/` scripts there, as root.

These are cleaned-up versions of the scripts we ran in December 2026. They were written from those, with addresses and keys taken out, and have been checked for syntax but not rerun on rented machines.
