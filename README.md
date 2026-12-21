# Delay-based location verification of NVIDIA Blackwell GPUs

[![CI](https://github.com/Bill-Foster-Illinois/dblv-blackwell/actions/workflows/ci.yml/badge.svg)](https://github.com/Bill-Foster-Illinois/dblv-blackwell/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

### How can we tell if a GPU has been smuggled or stolen?<br>How far away is it from where its Export License says it is supposed to be?

Under the ___Chip Security Act___, which I co-lead in the US House, exported advanced GPUs and other AI chips would have to carry a security mechanism that can verify they have not been diverted, by verifying their location, for example with a timed "ping" from a trusted server.

**How can this work in practice, even for a data center with tens of thousands of GPUs?**

This research project answers the key question:  
___How rapidly can a modern NVIDIA GPU securely respond to a "ping" from a trusted electronic "Sentry" at a known location?___  

Since nothing travels faster than the speed of light, the response time gives us an upper bound on the distance:  
For example, if the response time is under 10 microseconds, we know the GPU is within 1.5 km (about 1 mile) of the Sentry.

![Conceptual architecture: GNSS satellites locate a phone, which verifies its proximity to a secure FPGA dongle over UWB; the dongle connects by 100GbE fiber through the data center's network spine to a ConnectX-8 NIC and a Blackwell GPU](docs/images/dblv-architecture.jpg)
___Delay-Based Location Verification (DBLV) - Conceptual Architecture:___ _Multiple satellites locate a ground-based "Sentry" (iPhone with authenticated GNSS, Starlink terminal, or military downlink) connected via USB-C to a compact Secure FPGA Dongle, whose physical proximity is verified to within 15 cm via iPhone's Ultra-Wide-Band (UWB) RF interface. The FPGA dongle links via 100 GbE optical fiber to the data center network spine to perform Delay-Based Location Verification (DBLV) by measuring the timing of challenge and response packets that verify both the identity and location of an individual Blackwell GPU._

### The location can't be faked by the operator of a smuggled GPU, because:

- **The Sentry securely confirms the GPU's identity through SPDM:** it checks the GPU's certificate chain and establishes a shared secret key that exists only in the Sentry and inside the GPU chip.
- **The GPU uses the secret key to initialize its confidential AES encryption logic,** enabling it to receive messages sealed with the secret key.
- **For each timing measurement, the Sentry generates a new random challenge "nonce".** The nonce is random and unpredictable, so the location cannot be spoofed by "replaying" old stale nonce responses to the Sentry.
- **The Sentry seals the challenge nonce with the secret key, which, apart from the Sentry, only the GPU's AES logic holds.** So when the GPU correctly returns the nonce to the Sentry, that proves the response came from the correct GPU and nowhere else.
- **The Sentry simultaneously measures the round-trip time of the challenge and response, and the validity of the response packet,** verifying both the GPU's identity and the round-trip time from the Sentry.
- **Since nothing travels faster than light, the round-trip time sets an upper bound on the distance between the Sentry and the GPU.**

### Challenge / Response Timing Sequence
```mermaid
sequenceDiagram
    participant S as Sentry (verifier)
    participant H as Host (untrusted)
    participant G as GPU (confidential mode)
    Note over S,G: Once, at start-up: the Sentry runs the GPU's SPDM session to establish a shared secret key.<br/>The GPU uses the key to initialize its AES logic so that it can decrypt incoming challenges.<br/>(Other keys from the SPDM that are needed by the driver are returned to the Host).
    Note over S: Sentry generates random nonce,<br/>encrypts with secret key,<br/>records time, and transmits
    S->>H: encrypted nonce transmitted via network
    H->>G: Host sees incoming encrypted nonce<br/>and rings GPU's doorbell
    Note over G: GPU's copy engine uses AES logic and<br/>secret key to decrypt the encrypted nonce
    G->>G: decrypted nonce
    Note over G: Copy engine re-encrypts the nonce with return key<br/>and writes the response to host memory
    G->>H: Host sees response from GPU
    H->>S: Host sends response over network to Sentry
    Note over S: Sentry records arrival time and<br/>cryptographically verifies response,<br/>simultaneously confirming GPU identity<br/>and maximum distance to the GPU
```

### The Code in this Repository

The code in this repository is a proof-of-principle demonstration that confirms the identity and measures the round trip timing from a modern NVIDIA GPU, running standard firmware in confidential-computing mode. For these tests, the Sentry's role is emulated by a CPU on the same network fabric in a cloud GPU rental facility.  The repository includes everything needed to reproduce the experiments: the code, step-by-step guides, the measurements, and the lessons learned along the way.

## Results so far

Measured on [Verda](https://verda.com)'s cloud, December 2026: an RTX PRO 6000 Blackwell Server Edition in confidential-computing (CC) mode, in a confidential VM, NVIDIA driver 595.112.07.
Network tests used the rental cloud's network: each VM had its own hardware share (an SR-IOV function) of a real ConnectX-6 Dx card at 100 Gbit/s, using RDMA over Ethernet (RoCE), so the hypervisor was not in the data path.
Every answer was cryptographically verified: by the Sentry with its own key, or, for the GPU-alone runs, by the test.

| What was timed | Fastest round trip | Rounds |
|---|---|---|
| The GPU's AES in CC: doorbell to sealed response | **2.27 µs** | over a million |
| The GPU in CC, Sentry in the host's VM (UDP) | **4.84 µs** | 100,000 |
| Two ordinary VMs over RDMA, GPU simulated | 11.4 µs | 395,000 |
| The real GPU from another machine, over RDMA | **16.8 µs** | 150,000 |

16.8 µs bounds the GPU to about 2.5 km, or about 2.2 km after subtracting the GPU's own proven 2.27 µs.  
Most of the rest is the rental cloud's network: about 11 µs of wire and switches between the machines, measured by the cards' own time stamps.  
On a faster path, such as a direct connection to the network spine of a data center, a round trip time of about 6.5–10 µs looks reachable.  
Without CC, the same GPU round with plain copies took 2.70 µs on an ordinary VM (December 20), so the encryption itself costs nothing measurable.  
See [the results](docs/07-results.md) and [the network design note](docs/network-design.md).

## How to Reproduce it

The guide runs the cheapest tests first.  
Stages 0 and 1 need no GPU and cost nothing, and just verify the software setup on your local machine.

| Stage | What you do | Needs | Cost |
|---|---|---|---|
| [0. Build](docs/02-build.md) | Build everything and patch NVIDIA's open driver | Ubuntu 24.04 (or WSL) | free |
| [1. No GPU](docs/03-no-gpu.md) | Run the self-tests and simulators: the keys match NVIDIA's, the relay works, the round's logic holds | the same | free |
| [2. The network](docs/04-network-two-cpu-vms.md) | Time RDMA and live rounds between two cloud VMs | two small CPU VMs | about $0.25 |
| [3. The GPU](docs/05-gpu-session.md) | Run the key exchange through the relay, measure the GPU's floor, withhold a key, run strict rounds | one confidential GPU VM | about $10 |
| [4. Across a network](docs/06-gpu-from-another-machine.md) | Time the real GPU from another machine, over RDMA and UDP | the GPU VM and a CPU VM | in stage 3 |

Start with [what you need](docs/01-what-you-need.md) and [how it works](docs/how-it-works.md). Before renting anything, read the [lessons learned](docs/08-lessons-learned.md): each one cost us a restart, or an afternoon.

**Or let an AI agent drive.** Most of this project was done by Claude Code with Claude Opus 5.5, including running the rented machines. If you are brave, point an AI coding agent such as Claude Code at this repository, open an account at Verda or a similar GPU rental service with a prepaid balance of about $30 and no automatic top-up, sign in to its console in your browser, and see what happens. Stay nearby to approve what it does, and check at the end that every VM and its disk is deleted: stopped VMs still bill.

## What's in the repository

| Folder | Contents |
|---|---|
| [`sentry/`](sentry) | The Sentry: an SPDM requester for NVIDIA's GPUs (on DMTF's libspdm), NVIDIA's key schedule, the nonce sealer and checker, and the live-round timer |
| [`spdm-relay/`](spdm-relay) | The relay: a patch to NVIDIA's open driver and a small program, so that the Sentry runs the GPU's session and can withhold a key |
| [`semaphore-gate/`](semaphore-gate) | The round on the GPU: a test added to NVIDIA's `nvidia-uvm` module, its runner, a GPU simulator, live rounds over UDP and RDMA, and the shared-pages module for confidential VMs |
| [`scripts/`](scripts) | The session scripts used on the rented machines, made general |
| [`docs/`](docs) | The step-by-step guide, results, lessons learned, and design notes |

NVIDIA's driver is not included. The build scripts download [open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules) and apply the patches, checking the source first.

## Status and limits

This is a research prototype, tested on one kind of GPU (GB202) on one cloud.

- **Running SPDM on the Sentry, then giving the host's modified driver every key except the secret key, is a kluge to test the idea.** Nothing yet stops a host from running the session itself with NVIDIA's stock driver. Closing that would take a firmware update, ideally one that answers nonce challenges directly.
- **The inferred distance bound subtracts only what is proven.** Delays on the Sentry's side may come out of the round trip. Delays on the host's side may not, except the GPU's measured floor.  On bare-metal NICs and GPUs, where the network is faster, those host-side delays will be a larger share of the round trip.
- **The session scripts are a cleaned-up record, not rerun as published.** The scripts in [`scripts/`](scripts) were made general from the ones used on the rented machines and checked for syntax, but not rerun on rented machines. Expect to fix a step or two.
- **Hopper (H100) and B200 have not been run.** The code has paths for them, untested on hardware.  Volunteers welcome!

## Contributing

Questions, reproductions on other hardware and corrections are all welcome. See [CONTRIBUTING.md](CONTRIBUTING.md). To report a security problem privately, see [SECURITY.md](SECURITY.md).

## License

MIT, except the shared-pages kernel module (`semaphore-gate/shmem/`), which is dual MIT and GPL-2.0, as Linux requires a GPL-compatible module license. See [LICENSE](LICENSE) and [LICENSES/](LICENSES).

## Acknowledgements

Built on [NVIDIA open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules), DMTF's [libspdm](https://github.com/DMTF/libspdm) and [spdm-emu](https://github.com/DMTF/spdm-emu), and Linux's RDMA stack. Measured on rented machines from [Verda](https://verda.com).

If you use this work, please cite it: see [CITATION.cff](CITATION.cff).
