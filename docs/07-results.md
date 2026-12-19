# Results

Everything measured so far, in one place. All on Verda's cloud, December 11 and 12, 2026: an RTX PRO 6000 Blackwell Server Edition (GB202) in confidential-computing mode, in an AMD SEV-SNP VM, NVIDIA driver 595.112.07, clocks locked unless noted; CPU VMs with 4 vCPUs of an AMD EPYC Turin. Every network card was an SR-IOV function of a ConnectX-6 Dx at 100 Gbit/s. Every answer was cryptographically verified: by the Sentry with its own key, or, for the GPU-alone runs, by the test.

## Round trips

| What was timed | Fastest | 5% | Median | Rounds |
|---|---|---|---|---|
| The GPU alone: doorbell to sealed answer (the test's clock) | 2.27–2.56 µs | 2.41–2.68 | 3.32–3.57 | over 1,000,000 |
| The same at idle clocks | 7.00 µs | 7.18 | | |
| The GPU with the key withheld, the Sentry on the same VM, UDP | **4.84 µs** | 5.15 | 6.02 | 122,000 |
| The same, over software RDMA (the kernel's, not a card's) | 8.69 µs | 8.97 | 9.85 | 102,000 |
| Simulated GPU, two CPU VMs, RDMA | 11.39–11.89 µs | 12.11–12.40 | | 395,000 |
| — of which the network and both cards | 10.0 µs | | | |
| — the same over UDP: the network and both machines' handling | 20.0 µs | 23.0 | 28.1 | |
| **The real GPU, the Sentry on another machine, RDMA pull** | **16.77–16.92 µs** | 17.90–18.55 | 21.5–24.0 | 150,000 |
| The real GPU, the Sentry on another machine, UDP | 31.79–33.20 µs | 35.8–37.7 | 39.0–40.7 | 40,000 |

The simulated GPU's fastest round, 11.39 µs, is from the gap scan, with 10 µs between rounds; with no gap the scan gave 11.58. The runs that compared writes with pull gave 11.89 and 11.73.

## Parts

| Part | Fastest | How it was measured |
|---|---|---|
| The GPU | 2.27–2.56 µs | The test's own stamps, around the doorbell and the answer's tag |
| The host's hand-offs and doorbell | 0.29 µs | The runner's stamps |
| A card turning a write around, within one VM | 1.9 µs | The cards' own clocks |
| Card to card between the CPU VMs | 9.17 µs | The cards' own clocks |
| Wire and switches between the CPU VMs | 7.34 µs | The cards' port stamps |
| Wire and switches from a CPU VM to the GPU VM | 11.30 µs | The cards' port stamps |
| An idle path's extra cost (after 50 µs of quiet) | 6–7 µs | Gap scans; removed by two warm-up reads |
| The Sentry's own inbound share, over RDMA | about 0.5 µs, ±0.7 | The Sentry card's completion stamps |

## The distance bound

A round trip of *t* µs bounds the distance to about 150 × *t* metres: nothing travels faster than light in a vacuum, about 300 m a µs, and the signal goes there and back. Light in fiber covers only about 200 m a µs, but a cheater could relay by radio, so the bound uses the vacuum speed.

| From | Round trip | Bound | Bound less the GPU's floor (2.27 µs) |
|---|---|---|---|
| The real GPU, from another machine, today | 16.77 µs | 2.5 km | 2.2 km |
| The same with the cloud's placement as good as between the CPU VMs | about 13 µs (estimate) | about 2.0 km | about 1.6 km |
| A dedicated link or one rack, bare metal (estimate) | about 5–7 µs | about 0.75–1.0 km | about 0.4–0.7 km |

Only delays on the Sentry's side may be subtracted, and on the host's side only the GPU's proven floor. A host could hide distance in any other delay it reports. The estimates in the last two rows are from the parts above, not measured.

## What is shown, and what is not

**Shown:**

- A Sentry can run a Blackwell GPU's SPDM session through the host, and the GPU starts on it.
- The host can be given every key it needs but one channel's host-to-GPU key, and the GPU still runs normally. A probe proves both which channel the rounds use and that the host lacks that key.
- The GPU opens the Sentry's nonces and answers under the channel's other key, at full speed: over 200,000 strict rounds with no fault.
- A Sentry on another machine can time those rounds over RDMA, with the GPU's host in a confidential VM.

**Not shown:**

- Any GPU but the GB202 (RTX PRO 6000). Hopper, B200 and B300 are untested.
- A network path the experimenter controls: one switch, known fiber, bare metal.
- That a host can't simply load NVIDIA's stock driver and run the session itself. Stopping that needs a change outside this repository, for example in the GPU's firmware.
- A clean, subtractable measure of the Sentry's own share over RDMA.

The raw records are attached to the repository's [first release](https://github.com/Bill-Foster-Illinois/dblv-blackwell/releases/tag/v1.0): one archive of about 20 MB, about 98 MB unpacked. It holds the CSV files and logs of each GPU session, and of the pull runs between the CPU VMs (`2026-12-12-f/cpu-pull/`). The other stage 2 records were deleted with the CPU VMs, so their figures come from the runs' summaries. Left out on purpose: SPDM captures, which hold a real GPU's certificates, the Sentry's session logs, kernel logs and key files.
