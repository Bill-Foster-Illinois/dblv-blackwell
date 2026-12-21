# Reaching 10 microseconds: the Sentry on the data center's network

A design note for delay-based location verification (DBLV) on NVIDIA Blackwell GPUs, after the tests of December 11 and 12, 2026. It sets out what a round trip under 10 microseconds needs, what has been measured, what has not, and a design for the network path.

## The target

The Sentry is a trusted CPU, linked to the data center's network spine by about 50 m of 100 Gbit/s Ethernet fiber. The goal is a round trip under 10 microseconds: from the Sentry sending a sealed nonce to its receiving the GPU's sealed answer.

| Round trip | Distance bound | |
|---|---|---|
| 10 µs | 1.5 km | Light in vacuum covers 150 m of distance for each microsecond of round trip. An attacker could relay faster than fiber, so the bound uses vacuum. |
| 10 µs, less the GPU's 2.27 | 1.16 km | The same, if the GPU's own 2.27 µs is accepted as a floor no attacker can shorten. |

A GPU moved to another building, or another site, then fails. A GPU moved within the same hall does not.

## What has been measured

On Verda, an RTX PRO 6000 Blackwell (GB202) in a confidential VM, driver 595.112.07, clocks locked. See [`semaphore-gate/README.md`](../semaphore-gate/README.md).

| Part | Fastest | Median | Measured how |
|---|---|---|---|
| The GPU: doorbell to the sealed answer in host memory | 2.27–2.56 µs | 3.32–3.57 µs | Seven sessions; the low end on one VM |
| The host: the nonce handed to the test, the doorbell, the answer handed out | 0.29 µs | 0.52 µs | Live rounds, the Sentry on the GPU's VM; the sum of the three parts' fastest, and of their medians |
| The kernel's UDP loopback and socket calls, both ends busy-polling | 1.69 µs | 1.91 µs | The same live rounds; no network card in the path |
| The same, with blocking sockets | 7.71 µs | 7.92 µs | The same live rounds |
| **Round trip by the Sentry's clock, Sentry on the same VM** | **4.84 µs** | **6.02 µs** | Live rounds, 100,000, key withheld from the host |

**Without confidential computing, December 20.** An ordinary VM with the same kind of GPU, driver 580.196.07: the same doorbell round with plain copies in place of the decryption and encryption took 2.70 µs at the fastest (1,000,000 rounds), against 2.27 µs sealed. The encryption costs nothing measurable; the GPU's time is the doorbell and the PCIe trips. See [`07-results.md`](07-results.md).

**Across a network, December 12.** Two CPU-only VMs on Verda, each with an SR-IOV function of a ConnectX-6 Dx at 100 Gbit/s, the GPU simulated ([`semaphore-gate/README.md`](../semaphore-gate/README.md), "Between two machines"):

| Part | Fastest | Typical | Measured how |
|---|---|---|---|
| RDMA round trip within one VM, the card turning it around | 2.4–2.5 µs | 2.6–2.7 µs | NVIDIA's `ib_write_lat` |
| RDMA round trip between the two VMs | 9.7 µs | 13.0–13.5 µs | The same |
| Live rounds between the VMs: the network and both cards, rounds back to back | 10.0 µs | about 12 µs | The Sentry's time less the host's |
| The same after 100 µs or 1 ms idle | 12.8–14.1 µs | 17.6–18.5 µs | 6–7 µs more: the path wakes up |
| The same after an idle gap, with two warm-up reads first | 10.1–10.7 µs | 10.9–11.1 µs | `dblv_live --warmup 2` |
| Card to card between the VMs, by the cards' own clocks | 9.17 µs | 10.8 µs (5%: 9.32) | `dblv_live --card-times`; an upper bound |
| Card to card within one VM, the card turning it around | 1.91 µs | 1.94 µs | The same |
| Live rounds between the VMs over UDP, through the kernel, busy-polling | 20.0 µs | 28.1 µs (5%: 23.0) | `sim_live --address`, `dblv_live`; the network and both machines' handling |
| One RDMA read between the VMs, no far CPU | 9.46 µs | 11.37 µs | `ib_read_lat`; writes and sends echoed back, 9.7–9.8 at the fastest |
| Port to port between the VMs, the wire and switches alone | 7.34 µs | 7.55 µs at 5% | The cards' port stamps, `--hw-stamps`: the Sentry's port round trip less the host's port interval |

**The real GPU across a network, December 12.** The Sentry on a CPU VM, the RTX PRO 6000 in its confidential VM, channel 8's key withheld, the mailbox in shared pages and the Sentry pulling ([`semaphore-gate/README.md`](../semaphore-gate/README.md), "The real GPU from another machine"):

| Part | Fastest | 5% | Measured how |
|---|---|---|---|
| **Round trip by the Sentry's clock, RDMA pull, two warm-up reads** | 16.88 µs | **17.90 µs** | 10,000 rounds, 100 µs apart |
| The same, from the other CPU VM | **16.77 µs** | 18.23 µs | 10,000 rounds, 100 µs apart |
| The same, rounds back to back | 16.92 µs | 18.50 µs | 20,000 rounds |
| Over UDP, port stamps on both cards | 33.20 µs | 37.13 µs | 20,000 rounds |
| The wire alone, to the GPU VM | 11.30 µs | 14.32 µs | Port stamps: the Sentry's port less the host's |
| The GPU | 2.56 µs | 2.67 µs | The test's own stamps |

Verda's network is not the design's: each VM sits behind a virtual router, and the path between servers is unknown. It adds about 7 µs between the two CPU VMs, and about 11 µs to the GPU VM, which sits farther from both. Not yet measured: the 50 m fiber, and one switch layer on its own.

## The budget

| Part | Estimate | Basis |
|---|---|---|
| The GPU | 2.3–2.6 µs | Measured |
| The host's hand-offs and doorbell | 0.3–0.4 µs | Measured; less with the design below |
| Fiber, Sentry to spine, 50 m each way | 0.5 µs | About 5 ns per metre in fiber |
| Cabling, spine to the GPU server, about 50 m each way | 0.5 µs | Assumed |
| Switches: the spine and a leaf, each passed twice | 1–2 µs | Cut-through 100 Gbit/s switches, 250–500 ns a pass |
| The host's network card: frame in, frame out | 1–2 µs | Assumed, with kernel bypass and polling |
| The Sentry's network card and its own path | 1–2 µs | Assumed, the same |
| Sending 112 bytes at 100 Gbit/s | about 10 ns a hop | Negligible |
| **Round trip** | **about 6.5–10 µs** | |

- **Under 10 µs is within reach, with little to spare.** The GPU takes a quarter of it; the network cards and switches take most of the rest.
- **The kernel's network stack cannot be in the path.** Its loopback alone cost 1.7 µs busy-polling and 7.7 µs blocking, with no card at all. Across Verda's network, UDP took 20.0 µs at the fastest against RDMA's 10.0, and its 5% point sat 3 µs above its fastest, against 0.2 µs. Both ends need kernel bypass: RDMA over Converged Ethernet (RoCE), DPDK, or AF_XDP, on 100 Gbit/s cards such as NVIDIA ConnectX.
- **Everything that waits must spin.** Busy-polling on isolated cores at both ends, the GPU's clocks locked at their maximum, and cut-through switches. Each of these moved the times measured so far by microseconds.

## The confidential VM

The GPU runs in confidential-computing mode, inside a confidential VM. That is where the budget is least known.

- **A network card cannot write the guest's encrypted memory.** In AMD SEV-SNP and Intel TDX guests, devices reach only pages the guest has shared, unencrypted. Ordinary network drivers copy through bounce buffers there, which costs time on every frame.
- **Verda's VMs have a real card, not a virtual one.** Each has an SR-IOV function of a ConnectX-6 Dx at 100 Gbit/s passed through, so the hypervisor is not in the data path. (An earlier version of this note guessed otherwise.)
- **A card cannot write the RDMA library's queues there either.** The completion queue lives in the program's private memory, so the card's reports of finished work never arrive. Ubuntu's kernel cannot put those queues in shared pages. So the host in a confidential VM must send nothing: in pull mode the Sentry reads the ready and the answer from the shared mailbox by RDMA reads, and the host's card answers them by itself. That works: about 150,000 rounds with the real GPU on December 12, and between the CPU VMs as fast as the usual writes. It takes the host's network thread out of the path. It may be the better design anyway.
- **So the measurement needs a network card in the guest's own hands:** a card, or an SR-IOV function of one, passed through to the confidential VM, with its buffers in shared pages. Or a bare-metal host with the GPU in confidential mode, if the platform allows it. Which of these a given data center supports is a question for its operator.
- **Seen on December 12.** Verda's confidential VM has an SR-IOV function of a ConnectX card passed through, with RoCE. Memory registered the ordinary way does not work: connections are set up, but the card's writes land in the guest's bounce buffers and never reach the program. NVIDIA's `ib_write_lat` hangs the same way. So the mailbox must be in pages the guest has shared, which an ordinary program cannot ask for: it takes a small kernel module that allocates them and hands them to the card, as a dma-buf ([`semaphore-gate/shmem/`](../semaphore-gate/shmem/), run on December 12). Their contents are sealed, so sharing them costs nothing. Later, trusted I/O (AMD SEV-TIO, Intel TDX Connect) would let a card the guest has checked write its private memory.

## A design for the network path

The nonce is sealed, so it needs no protection on its way. Nor does the answer. The GPU's copy engine already reads the sealed nonce from unprotected host memory, and writes the sealed answer there. So the network card can do the same.

| Step | Done by | Action |
|---|---|---|
| Before the round | Host | Takes the channel's next IV, queues the round with its doorbell held, and sends the IV to the Sentry. Registers the copy engine's input buffer, in shared, unprotected host memory, with the network card. |
| 1 | Sentry | Seals a fresh nonce for that IV. Writes it straight into the host's input buffer by RDMA, with a flag after it. **Its clock starts.** |
| 2 | Host CPU | Spinning on the flag, sees it, and rings the doorbell. About 0.1 µs. |
| 3 | GPU | Decrypts the nonce, encrypts the answer into shared host memory. |
| 4 | Host CPU | Spinning on the answer's tag, sees it, and posts an RDMA send of the answer, already in place. |
| 5 | Sentry | Receives it. **Its clock stops.** Opens it with the channel's GPU-to-host key and checks it. |

- **No receive thread, and no copy.** The mailbox and the runner's network thread of the live rounds drop out. The host's part shrinks to two polls and a doorbell.
- **Or the Sentry pulls, and the host sends nothing.** In step 4 the Sentry reads the answer from host memory by RDMA reads, several in flight, in place of the host's send. That is what a host in a confidential VM needs (see above), and it measured the same as writes. The Sentry's clock stops at the first read that carries an answer that opens; a read that shows only the round's number does not count.
- **Warm the path, or time a burst.** After 50 µs or more of quiet, Verda's path took 6–7 µs longer; it starts to cool within 10–20 µs. About 1.3 µs of that is each card waking, the rest the network. Two RDMA reads by the Sentry straight before the nonce removed it, but their effect fades within 5–10 µs. Simpler still: time a burst of rounds back to back and take a low percentile. In bursts of 1,010 rounds, rounds 11 on gave a 5% point of 10.12–10.25 µs every time. The first round on a new connection can take 1 ms.
- **A burst's 5% point is the measure to use.** Over 200 bursts and 14 minutes it stayed within 10.14–10.36 µs, with no drift: a spread of 33 m of distance, and about 12 m for 90% of bursts. A burst's median varied from 10.4 to 13.3 µs.
- **Bulk traffic on the same cards** (up to 44 Gb/s, all Verda allowed) added at most 0.3 µs. A full link, and a busy switch, are still untested.
- **The hosts are not the problem.** By the cards' own clocks, 9.2–9.3 µs of the 10.0 passes card to card; both machines' PCIe and software add about 0.7 µs. The budget is the cards and the network: a card turning a write around takes about 1.9 µs, and Verda's network about 7.3 more.
- **One write each way.** The round number sits just after the data it guards, so one RDMA write carries both. Writes, sends and reads cost the same within 0.3 µs on Verda; writes need no receive buffers at the far end.
- **Time at the Sentry's port.** The Sentry's own delays are on the trusted side, so its round trip can be taken between its card's port stamps: the nonce leaving, the answer arriving. Nothing on the far side can come out, except a GPU floor once proved. Over UDP that removed 5.6–7.8 µs; with RDMA the Sentry's share is about 0.5–1 µs. RDMA's reliable writes cannot be port-stamped, so this takes raw Ethernet or UDP at the Sentry, with a kernel bypass at the host.
- **Time the warm-up.** An RDMA read of the host's mailbox times the network and both cards with no host CPU. The warm-up reads are such reads: timed, they check the path just before each round.
- **The same rules as now.** The Sentry seals only for an IV after the last; a queued round must get its nonce; the host cannot open a nonce, since it lacks the channel's host-to-GPU key ([`spdm-relay/README.md`](../spdm-relay/README.md), "Every key but one").
- **Could the network card ring the doorbell itself?** A write by one PCIe device into another's register space would take the CPU out entirely. In confidential mode that is very unlikely to be allowed, and it saves only about 0.1 µs. Not pursued.

## Next steps

1. **A software prototype of the RDMA path, with no special hardware.** Done, December 12: `semaphore-gate`, "Over RDMA". The Sentry writes each nonce into the test's mailbox and the host writes the answer back, over Linux's software RoCE (`rdma_rxe`). With the simulator, and then with the GPU and the withheld key: 102,000 rounds, all checked. Its times, 8.7 µs at the fastest, are the kernel's and mean nothing for a card. It still has the mailbox and the runner's thread of the live rounds, not yet steps 1 to 5 as above.
2. **The mailbox in shared pages, over the VM's ConnectX card.** A kernel module that allocates the mailbox in pages the guest shares, and a dma-buf for the card to register. Verda's VM then gives a first time for a real card's RDMA into a confidential VM, looped back through the card. Built and run December 12 ([`semaphore-gate/shmem/`](../semaphore-gate/shmem/), and "Shared pages" in [`semaphore-gate/README.md`](../semaphore-gate/README.md)): the card writes the shared mailbox, but cannot write the RDMA library's queues, so the host sends nothing and the Sentry pulls.
3. **The Sentry on a second VM, on Verda** (the guide's stages 2 and 4). Done without a GPU on December 12: two CPU VMs, see "What has been measured". With the GPU's VM, the round end to end, December 12: 16.77 µs at the fastest over RDMA, the Sentry pulling, 31.79 over UDP; see "What has been measured". Still to do: the SPDM session over a real network, and the GPU's 3-to-5-second wait at start-up. Verda's network adds 7–11 µs, so its times are an upper bound.
4. **The real budget on bare metal.** One GPU node and one CPU node, 100 Gbit/s cards with RDMA, one switch layer, then two, and a spool of fiber of known length. Measure each part of the table above. Use the cards' hardware timestamps, where the fabric provides them, to split the network's share from the hosts'.

## Open questions

- Can a network card be passed through to a confidential VM, and can it register shared pages for RDMA there? On Verda, yes to both (December 12). Still open: a way to put the RDMA library's own queues in shared pages, so that a host in a confidential VM can send.
- What do the spine and leaf switches add, per pass, at 100 Gbit/s?
- Does a confidential VM add to the GPU's own time, against bare metal? All measurements so far are in one.
- On one GPU VM the GPU's floor was about 0.25 µs lower than on the others: 2.27 µs against 2.54–2.57. Is that a property of the machine? It has been seen once.
- On Verda about 1.3 µs of the idle cost is each card, and about 4 µs the network. Which part of the network, and does a 50 m link to the spine do the same?
