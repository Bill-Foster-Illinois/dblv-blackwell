# Stage 4. The real GPU from another machine

The Sentry moves to a CPU VM, and times the real GPU across the cloud's network. This runs in the same GPU session as restart 3 of [stage 3](05-gpu-session.md): the host still lacks channel 8's host-to-GPU key.

**Needs:** the GPU VM after `session3-withheld-key.sh`, and a CPU VM from [stage 2](04-network-two-cpu-vms.md), on the same private network. **Records:** Verda, December 12, 2026, FIN-03; folder `2026-12-12-f` of the [release archive](https://github.com/Bill-Foster-Illinois/dblv-blackwell/releases/tag/v1.0). This was a GPU session of its own, not the one whose figures stage 3 gives: here the GPU's own floor was 2.55–2.57 µs.

## Why RDMA needs two extra pieces here

The GPU's host is a confidential VM (AMD SEV-SNP). Its memory is encrypted, and a network card can't write it: the card's writes land in bounce buffers, and the program never sees them.

1. **Shared pages.** `semaphore-gate/shmem/dblv_shmem.ko` gives the runner pages the VM has shared with devices, as a dma-buf, and the runner puts the mailbox there (`--shared-mailbox`). The card then writes the Sentry's nonce straight into it. The mailbox holds only sealed nonces and sealed answers.
2. **Pull mode.** The card still can't write the RDMA library's completion queue, which lives in the program's private memory. So the host sends nothing over RDMA. The Sentry writes the nonce, then polls the mailbox for the answer with RDMA reads, several in flight, which the host's card answers by itself (`dblv_live_rdma --pull`). The Sentry stops its clock at the first read whose answer opens to its nonce.

## Run it

Fill in `scripts/config.sh`: `HOST_VM` and `HOST_PRIVATE` are now the GPU VM; `SENTRY_VM` is the CPU VM. Then, from your machine:

```bash
scripts/run-remote-rounds.sh
```

The script was checked for syntax, but not rerun on rented machines. It copies the session's test-only key to the Sentry's VM, starts a runner on the GPU VM for each test (`scripts/gpu/serve-remote.sh`), runs the Sentry, and copies the records back. UDP runs first: a round whose nonce never arrives stops the GPU's channel in strict mode, and the GPU then needs a restart.

## What we measured

210,400 rounds from the two CPU VMs, every answer checked, nothing flagged, no fault. The table shows a selection, with one run on the GPU's own VM for comparison. Round trips by the Sentry's clock:

| Run | Rounds | Fastest | 5% | Median |
|---|---|---|---|---|
| UDP on the GPU's own VM, for comparison | 20,000 | 4.90 µs | 5.18 | 6.05 |
| UDP across machines, port stamps on both cards | 20,000 | 33.20 µs | 37.13 | 40.73 |
| **RDMA pull, rounds back to back** | 20,000 | **16.92 µs** | 18.50 | 24.04 |
| RDMA pull, 100 µs gap | 10,000 | 23.23 µs | 27.11 | 29.60 |
| **RDMA pull, 100 µs gap, 2 warm-up reads** | 10,000 | **16.88 µs** | **17.90** | 21.49 |
| RDMA pull from the other CPU VM | 20,000 | 16.82 µs | 18.30 | 23.62 |
| **RDMA pull from the other CPU VM, 100 µs gap, 2 warm-up reads** | 10,000 | **16.77 µs** | 18.23 | 22.10 |

| Part | Fastest |
|---|---|
| The GPU: doorbell to sealed answer | 2.56 µs |
| The wire and switches alone, by the port stamps | 11.30 µs |
| The host's port, nonce in to answer out (UDP) | 13.51 µs |

## What it means

- **The real GPU answers a Sentry on another machine, with a key withheld from its host.** Over RDMA it took half as long as over UDP.
- **The network is most of it.** 16.9 µs less the GPU's 2.6 leaves about 14.3 µs for the cards, the wire and the polling. The GPU VM sat farther from the CPU VMs than they sat from each other: 11.3 µs of wire, against 7.3. Both CPU VMs were the same distance from it.
- **Warm-up reads hold the 5% point after a gap:** 17.9 µs, against 27.1 without.
- **The distance bound:** 16.77 µs, the fastest round, is about 2.5 km at 150 m/µs; less the GPU's proven 2.27 µs floor, about 2.2 km.

## Tried, and no help

- **More reads in flight.** A second connection (`--pull-connections 2`) raised the reads from about 24 a round to 41, with no change: the fastest round is one where a read arrives just as the answer is ready.
- **The Sentry card's own stamps** (`--pull-stamps`) put the Sentry's inbound share at about 0.5 µs. But mapping the card's clock onto the CPU's takes a reading of 1.4 µs in these VMs, so each value is uncertain by ±0.7 µs: too loose to subtract from a distance bound.
- **A Sentry in a confidential VM, over a real card.** Its own completion queue fails as the host's did. The Sentry need not run in one.

## When you're done

Copy anything else you want off the VMs, then delete all of them, with their disks. On Verda a shut-down VM is still billed. See [renting on Verda](renting-on-verda.md).

Next: [the results in one place](07-results.md).
