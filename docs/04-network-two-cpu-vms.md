# Stage 2. Two CPU VMs: the network alone

Before paying for a GPU, measure what the network adds. Two of the cheapest CPU VMs, on the same private network, each with an RDMA-capable card, stand in for the Sentry's machine and the GPU's host. The GPU is simulated: `sim_live` answers each nonce in place, in about 1–2 µs.

**Cost:** about $0.06 an hour for each VM; one to two hours in all. **Records:** the figures below are from Verda, December 12, 2026 (FIN-03; 4 vCPUs of an AMD EPYC Turin at 4.0–4.2 GHz; an SR-IOV function of a ConnectX-6 Dx at 100 Gbit/s). These VMs are not confidential, so RDMA into ordinary memory works there. The records of these runs were deleted with the VMs, so the figures below come from the runs' summaries. Only later pull runs between the same VMs survive, in the [release archive](https://github.com/Bill-Foster-Illinois/dblv-blackwell/releases/tag/v1.0) (`2026-12-12-f/cpu-pull/`).

## 2.1 Rent and set up the VMs

1. Rent two CPU VMs in one location, with your SSH key. See [renting on Verda](renting-on-verda.md).
2. On each, install the RDMA driver and tools:

   ```bash
   ssh -i ~/.ssh/dblv root@VM 'bash -s' < scripts/cpu-vms/setup-vm.sh
   ```

   It should list an RDMA device on the main interface (for example `rocep4s0`, `netdev eth0`), and hardware transmit and receive stamps.
3. On your machine, build what the VMs will run, and fill in `scripts/config.sh` (from `config.example.sh`): `HOST_VM` and `HOST_PRIVATE` for one VM, `SENTRY_VM` for the other.

   ```bash
   sentry/build.sh               # with the RDMA libraries installed: builds dblv_live_rdma
   scripts/build-sim-live.sh
   ```

## 2.2 to 2.5 Run the tests

```bash
scripts/cpu-vms/run-network-tests.sh
```

It copies the programs over, runs each test, prints a line for each, and copies the Sentry's records back. About 30 minutes. Each test can also be run alone: `perftest`, `rounds`, `idle`, `bursts`, `udp`.

## What we measured

**2.2 The cards alone** (NVIDIA's perftest, 8 bytes; round trips):

| Test | Between the VMs | Within one VM, through its card |
|---|---|---|
| RDMA write, echoed back | 9.7 µs fastest, 13.0–13.5 typical | 2.4–2.5 µs |
| RDMA read, one read | 9.46 µs | 2.34 µs |

**2.3 Live rounds, simulated GPU** (20,000 rounds each, rounds back to back):

| Mode | Fastest | 5% |
|---|---|---|
| The Sentry writes the nonce; the host writes the answer back | 11.89 µs | 12.11 µs |
| The Sentry writes the nonce, then pulls the answer with RDMA reads (`--pull`) | 11.73 µs | 12.40 µs |
| The network and both cards alone: round trip less the host's part | 10.0 µs | |

**2.4 Idle gaps.** After 50 µs or more of quiet, a round takes 6–7 µs longer: the path starts to cool within 10–20 µs. Two RDMA reads straight before the nonce (`--warmup 2`) bring it back to 10.1–10.7 µs at the fastest, but their effect fades within 5–10 µs. Bursts of 1,010 rounds back to back, dropping the first 10, gave a 5% point of 10.12–10.25 µs every time; over 200 bursts in 14 minutes, 10.14–10.36 µs, with no drift.

**2.5 UDP through the kernel, with the cards' port stamps:**

| Part | Fastest | 5% |
|---|---|---|
| The Sentry's software round trip | 23.31 µs | 26.98 µs |
| The Sentry's port: nonce out to answer in | 17.14 µs | 19.29 µs |
| The host's port: nonce in to answer out | 9.39 µs | 9.77 µs |
| **The wire and switches alone** (Sentry's port less host's) | **7.34 µs** | **7.55 µs** |

## What it means

- **RDMA, not the kernel.** UDP took twice as long as RDMA, with a far wider spread.
- **The network sets the floor.** By the cards' own clocks, 9.2–9.3 µs of the 10.0 passes card to card. Verda's wire and switches take about 7.3 µs of that; a card turning a write around takes about 1.9.
- **Pull costs nothing.** That matters in stage 4, where the GPU's host can't send.
- **Keep the path warm, or time a burst.**

More detail, including load tests and card clocks: [`semaphore-gate/README.md`](../semaphore-gate/README.md), "Between two machines". Next: [stage 3, the GPU](05-gpu-session.md).
