# Semaphore-gate experiment, steps 1 to 4

This folder holds a test for one question behind low-latency delay-based location verification on NVIDIA GPUs. Can a GPU channel wait on a word of host memory, and start a copy-engine round the moment that word is written, with no CPU work in between?

- **Step 1** runs without Confidential Computing, on any NVIDIA GPU that the open driver supports. It proves the code and gives first timings.
- **Step 2** runs only in Confidential Computing mode, on Hopper or Blackwell. After the gate the copy engine decrypts the nonce into protected GPU memory, checking its authentication tag, and encrypts it back out. That is the round a GPU must do in that mode.
- **Step 3**, the doorbell, is the same round with no gate in host memory. The round is queued on the GPU with its doorbell held back, and the CPU rings the doorbell, as NVIDIA's driver itself launches work in that mode. The figure that matters is the time from the doorbell to the encrypted answer.
- **Step 4**, the plain doorbell, is step 3's round without Confidential Computing: two plain copies in place of the decryption and the encryption. It shows how much of step 3's time is the encryption, and lets live rounds run between ordinary GPU VMs. It proves nothing about the GPU's identity, since there are no keys: it is for timing only. It ran on December 20, 2026: see "Steps 1 and 4 on a GPU".

**Status.** Step 3 works on a real GPU. On Verda, on December 11 and 12, 2026, an RTX PRO 6000 Blackwell Server Edition (GB202) in Confidential Computing mode ran over a million doorbell rounds with no fault and no flag, some on channels keyed from a session a Sentry ran (see `../spdm-relay`). **Lock the GPU's clocks.** Left alone, the GPU drops to its idle clocks about 11 seconds after it starts, and these small rounds do not wake it. With the clocks locked at their maximum and without the two optional flushes (`--no-barrier`), the fastest round from the doorbell to the encrypted answer in host memory took 2.56 microseconds, and 5% of rounds took 2.68 or less. At idle clocks the same took 7.00 and 7.18. See "Step 3 on a GPU" below. The nonce can also come from the Sentry itself, sealed with the channel's key from the relayed session. On December 12 the GPU opened 200,001 of the Sentry's nonces, every answer checked with the Sentry's key, and the rounds were as fast as on the test's own nonces (see "The Sentry's nonces" and "The sixth check"). Later the same day the host was given every key but that channel's host-to-GPU key, so that it could not read or seal a nonce itself, and the GPU answered 200,001 of the Sentry's nonces just the same (see "The seventh check"). Then a Sentry on a CPU VM timed the GPU across Verda's network, reading the answers by RDMA from a mailbox in shared pages: 16.77 microseconds at the fastest, 210,400 rounds in all, every answer checked (see "The real GPU from another machine"). Step 2 cannot work on a real GPU: its gate is a plain read of host memory, which faults in that mode. Steps 1 and 4 ran on December 20, without Confidential Computing: the plain doorbell took 2.70 microseconds at the fastest, slower than step 3's sealed round, so the encryption costs nothing measurable (see "Steps 1 and 4 on a GPU").

## What one round does

The test submits one piece of work to the GPU and then times it from the CPU.

| Order | Done by | Action |
|---|---|---|
| 1 | GPU | Writes semaphore A, to report that it reached the gate. |
| 2 | GPU | Waits on semaphore B. This is the gate. |
| 3 | CPU | Leaves the GPU parked for a set time. |
| 4 | CPU | Writes a fresh 16-byte nonce to the input buffer, then writes B. The clock starts. |
| 5 | GPU | Writes semaphore C, a marker straight after the gate. |
| 6 | GPU | Copies the nonce from host memory into GPU memory, and back out to host memory. |
| 7 | CPU | Sees C, and sees the nonce in the output buffer. The clock stops for each. |

The nonce is written only after the GPU is parked, as a network card would deliver it. If the gate did not hold, the output buffer receives stale data and the round is flagged.

## What one secure round does (step 2)

**In Confidential Computing mode the GPU may not write host memory in the clear.** On Verda, on December 11, 2026, the driver's own host test made one plain semaphore write to host memory. The GPU stopped with an MMU fault of type `FAULT_CC_VIOLATION`, and needed a reboot. So step 2 signals only through the copy engine's encrypted writes, and the CPU watches for each authentication tag to change from zero.

| Order | Done by | Action |
|---|---|---|
| While building the work | CPU | Reserves the channel's next encryption IV, and notes the IVs the GPU will use for its three encryptions. |
| 1 | GPU | Encrypts 16 bytes into host memory: "parked". |
| 2 | GPU | Waits on semaphore B in host memory: the gate. |
| 3 | CPU | Sees the "parked" tag. Leaves the GPU parked, then encrypts a fresh 16-byte nonce with the reserved IV, as the Sentry would. Writes it and its tag, then writes B. The clock starts. |
| 4 | GPU | Encrypts a marker into host memory, if asked. |
| 5 | GPU | The copy engine decrypts the nonce into protected GPU memory, and checks its tag. |
| 6 | GPU | The copy engine encrypts it back out to host memory, with a new tag, behind a system memory barrier. |
| 7 | CPU | Sees the answer's tag. The clock stops. When the work is over, decrypts all three of the GPU's writes, and checks the answer is the nonce. |

**The gate word B cannot be in host memory in this mode.** On the second try, the encrypted "parked" arrived, and then the GPU's wait on B faulted: `FAULT_CC_VIOLATION`, `ACCESS_TYPE_VIRT_READ`. The GPU needed a reboot. In this mode the CPU, or a network card, can reach the GPU only through buffers the copy engine decrypts. A likely next design: stage the whole round in GPU memory beforehand, and start it by writing the channel's doorbell register, the way NVIDIA's driver launches work in this mode. That is step 3, below.

## What one doorbell round does (step 3)

A doorbell is a register on the GPU. Writing a channel's token to it tells the GPU to look at the work queued for that channel. In Confidential Computing mode the queue itself sits in protected GPU memory, which the CPU cannot write, so NVIDIA's driver launches every piece of work through a "work launch channel". That channel decrypts the work into GPU memory, writes the queue entry, and then rings the target channel's doorbell from the GPU. The driver keeps its work launch channel itself queued and waiting, and starts it "just by ringing a doorbell", in the words of its own comment.

Step 3 uses the same path, with one change, made by a small hook that `apply_to_driver.py` adds to `uvm_channel.c`. For the one push the test names, the launch writes the queue entry but does not ring the doorbell. The test rings it from the CPU.

| Order | Done by | Action |
|---|---|---|
| 1 | CPU | Builds the round: an optional encrypted marker, the decryption of the nonce, the encryption of the answer. Reserves the IV for the nonce, and notes the IVs of the GPU's encryptions. |
| 2 | CPU | Encrypts a fresh nonce with the reserved IV, as the Sentry would, and writes it and its tag to host memory. |
| 3 | CPU, then GPU | Ends the push. The driver's work launch queues the round on the GPU, and, because of the hook, leaves its doorbell alone. |
| 4 | CPU | Waits for the park time, and checks that no tag has appeared. Then rings the doorbell. The clock starts. |
| 5 | GPU | Encrypts the marker into host memory, if asked. |
| 6 | GPU | Decrypts the nonce into protected GPU memory, checking its tag. |
| 7 | GPU | Encrypts it back out to host memory, with a new tag, behind a system memory barrier. |
| 8 | CPU | Sees the answer's tag. The clock stops. When the work is over, decrypts the GPU's writes, and checks the answer is the nonce. |

- **The nonce comes before the work is queued.** In use, it would come after, and before the doorbell. In the test, a round that starts before the doorbell then finds a good nonce. It is flagged, and does not fail. A decryption that failed its tag check would end the run, and perhaps need a reboot.
- **If the driver rings the doorbell anyway**, because this release launches work some other way, the test sees that its push was never held, flags the round `0x20`, and stops.
- **Nothing in a round touches host memory in the clear.** The GPU only reads encrypted buffers through the copy engine, and only writes them through it.

The keys are the channel's own, which the driver derived from its SPDM session with the GPU. The calls are those of the driver's own encryption test (`uvm_ce_test.c`).

- **Key rotation is off during a run.** A rotation waits for every channel to go idle, and a parked or queued channel is not idle. A rotation between reserving an IV and using it would also change the key. The driver's own channel tests switch it off the same way. It is switched back on afterwards, if it was on.
- **The channel is a choice.** `--channel cpu-to-gpu` (the default) or `--channel gpu-to-cpu`, for steps 2 and 3. Which kind of channel is faster is one of the things to measure.

## What one plain doorbell round does (step 4)

Without Confidential Computing the driver launches work the ordinary way: the CPU writes the queue entry, then the channel's write pointer (GPPut), then rings the doorbell, all in `write_gpu_put()`. A second hook that `apply_to_driver.py` adds to that launch (`internal_channel_submit_work()` in `uvm_channel.c`) writes GPPut for the one push the test names, but not the doorbell. The test rings it from the CPU, as in step 3.

| Order | Done by | Action |
|---|---|---|
| 1 | CPU | Zeroes the output buffer, and writes a fresh nonce to the input buffer (or, for a live round, a stale value until the Sentry's nonce comes). |
| 2 | CPU | Builds the round: an optional marker (a plain semaphore release), a copy of the nonce from host memory into GPU memory, a flush within the GPU, and a copy back out to host memory. |
| 3 | CPU | Ends the push. The ordinary launch writes GPPut and, because of the hook, not the doorbell. |
| 4 | CPU | Waits for the park time, or for the Sentry's nonce, and checks that nothing has run. Then rings the doorbell. The clock starts. |
| 5 | GPU | Writes the marker, if asked. |
| 6 | GPU | Copies the nonce into GPU memory, and back out to host memory behind a system memory barrier. |
| 7 | CPU | Sees the whole nonce in the output buffer. The clock stops. |

- **The same path as step 3, less the AES-GCM.** The doorbell, the copy engine's start, its reads and writes across PCIe, and the flushes are the same. The difference between the two floors is what the encryption costs.
- **For timing only.** With no keys, the host could answer for the GPU. A Sentry checks only that the answer is its nonce.
- **Live rounds work the same.** The mailbox and the messages are unchanged. The Sentry runs with `--plain`: it sends the nonce in the clear, in place of the sealed one, and checks that the answer is the nonce. The IV in each ready is a stand-in, the round's number in the counter and the rest zero, so the Sentry's check that IVs go up still holds. A nonce that does not come in time is replaced by one of the test's own, and the round is flagged `0x40`. `--strict` is refused: it is for a withheld key.
- **On Volta and later GPUs.** The hook writes GPPut as the driver's `write_gpu_put()` does on those GPUs, leaving out only the doorbell. A GPU that starts work on the GPPut write alone would run the round early, and every round would be flagged `0x1`.
- **A driver tree patched before this hook counts as patched.** `apply_to_driver.py` sees its own marker and stops. Patch a fresh tree. On a tree without the hook, every plain round is flagged `0x20`, and the run stops.

## The Sentry's nonces

In the rounds above, the CPU seals each nonce with the driver's keys. In use, the Sentry seals it, and the host only passes it on. With `--sentry-nonces` the test does that. Blackwell only.

The Sentry can seal for the GPU because it ran the SPDM session (`../spdm-relay`) and so holds the export master key. On Blackwell every copy-engine channel's keys come from a seed chain on that key (`../sentry`, "The key schedule"). What the Sentry needs besides is which channel the rounds run on, and the channel's next IV. Both are read from the driver's source, release 595.112.07:

- **The IV.** Twelve bytes: a counter in the first four, least significant first, and a count of IV rotations in the other eight. Each encryption by the CPU takes the next counter (`ccslIncrementIv`). The GPU's copy engine decrypts with its own count of the same, so the two stay in step only if every IV the CPU takes is used, in order.
- **No mask.** On Blackwell a copy-engine channel's IV mask is zero (`confComputeKeyStoreRetrieveViaChannel_GB100`), so the driver's IV is the AES-GCM IV. On Hopper it is not, and Hopper names its keys by engine instead.
- **IV rotation keeps the key.** When a channel nears the end of its counters, the driver resets the counter to 1 and adds one to a rotation count in bytes 4 to 7. The key does not change. A driver normally does this after about 2^31 messages. With the driver's built-in tests switched on, which the test needs, it does it after every 500 or so, unless told otherwise. `../spdm-relay/load.sh --gate-test` tells it otherwise (`uvm_conf_computing_channel_iv_rotation_limit=2147483647`), so that the Sentry's table of consecutive IVs stays valid. Seen on a GPU, December 12: see "The sixth check".
- **No associated data, and no key rotation.** The driver seals the nonce with no associated data. On Blackwell rotation of the kernel's keys, which these channels use, is switched off (`confComputeEnableKeyRotationSupport_GB100`), and the test switches rotation off during a run in any case.

Which channel, the Sentry finds for itself. A first short run, on the test's own nonces, writes what went to the GPU and what came back (`--crypto-out`). The Sentry tries each channel's keys in turn until one opens the nonce to the nonce the record holds, and opens the GPU's answer to it too. It then seals fresh nonces for the channel's next IVs. The second run uses them.

| Order | Done by | Action |
|---|---|---|
| 1 | Sentry | Runs the GPU's SPDM session through the relay, and writes the export master key to a file (`sentry_nv_test --key-out`). TEST-ONLY. |
| 2 | Host | A short doorbell run on one chosen channel, with `--crypto-out`. |
| 3 | Sentry | `dblv_nonce prepare`: finds the channel's place in the seed chain, and seals fresh nonces for the IVs after the last one used. The table goes to the host. The nonces in the clear stay with the Sentry. |
| 4 | Host | The doorbell run, with `--sentry-nonces` and `--crypto-out`. For each round the test takes the channel's next IV as before, and puts the Sentry's nonce for that IV in place. The GPU decrypts it, and encrypts the answer. The test never sees the nonce in the clear, and does not decrypt the answer. |
| 5 | Sentry | `dblv_nonce check`: each answer must open, with the channel's GPU-to-host key, to the nonce sealed for that round's IV, and no nonce may be used twice. |

- **An IV with no nonce in the table.** If other work takes some of the channel's IVs between the two runs, the table's first entries go unused, and the rounds use later ones. A round whose IV has no entry uses the test's own nonce, so that the IVs stay in step, and is flagged `0x40`. The table is read where the test stands, and an entry is used only if its whole IV matches.
- **A wrong key would cost a reboot.** A nonce sealed with the wrong key fails its tag check on the GPU, which stops the channel. So the Sentry seals only with keys that have just opened the test's own nonces on the same channel. Pass `--channel-index` to both runs, so that the driver cannot move the rounds to another channel.
- **The Sentry's check is a separate step.** `dblv_nonce check` exits 0 if every round checks and at least one used the Sentry's nonce, 1 if any round fails, and 3 if every round checks but none used the Sentry's nonce.
- **Handed the export master key, the host has the channel's keys too.** That shows the Sentry's keys are the GPU's, but proves nothing about the host. The next section keeps the key from it.

### With the channel's key withheld from the host

With `sentry_nv_test --withhold-channel 8`, the Sentry gives the host's driver every key it needs but channel 8's host-to-GPU key (`../spdm-relay`, "Every key but one"). The host then cannot open a nonce the Sentry seals for channel 8, nor seal one the GPU accepts. Three things change for the test:

- **No calibration run.** The host cannot seal a nonce for the channel, so there is no run on the test's own nonces to find the channel from. The Sentry chose the channel, and the channel's IVs start at counter 1, so `dblv_nonce prepare-fresh` seals for counters 1 on.
- **A probe first.** A probe round (`--probe`) has the GPU encrypt the marker and nothing else: no IV is taken, nothing is decrypted, nothing can fail on the GPU. The host also seals a test nonce with its own key for the channel, which never goes to the GPU. `dblv_nonce probe` then checks that each marker opens with channel 8's GPU-to-host key, so the rounds run on channel 8, and that the host's test nonce does not open with channel 8's host-to-GPU key, so the host does not hold it. It names the channel the rounds did run on, if not 8.
- **Strict.** With `--strict`, a round whose IV has no nonce in the table queues no decryption, is flagged `0x80`, and ends the run, rather than fall back to the test's own nonce, which would fail on the GPU and stop the channel. The CPU has then taken an IV the GPU has not used, and the channel's IVs stay out of step until `nvidia-uvm` is loaded again.

## Live rounds: the Sentry's clock

In every run above, the clock runs on the host, from its doorbell, and the Sentry's nonces, if any, are handed over in a table before the run. In use, the Sentry times the round itself: from sending a nonce to receiving the answer. Live rounds (`--live`) do that. The Sentry is `../sentry/dblv_live`, a process of its own, here or across a network.

| Order | Done by | Action |
|---|---|---|
| 1 | Sentry | Says hello over UDP, and how many rounds. |
| 2 | Test | Takes the channel's next IV, builds the round, queues it with its doorbell held, and posts the IV in a mailbox in the runner's memory. |
| 3 | Runner's network thread | Sees the post, and tells the Sentry: round k is ready, for this IV. |
| 4 | Sentry | Seals a fresh nonce for that IV, waits as long as it likes, and sends it. **Its clock starts.** |
| 5 | Runner's network thread | Writes the sealed nonce into the mailbox. |
| 6 | Test | Spinning on the mailbox, finds the nonce, puts it in place, and rings the doorbell. |
| 7 | GPU | Decrypts the nonce, encrypts the answer. |
| 8 | Test, then the network thread | The test sees the answer's tag and posts the answer; the thread sends it, with the host's time stamps. |
| 9 | Sentry | **Its clock stops.** It opens the answer with the channel's GPU-to-host key and checks it is the nonce. |

- **The sealed nonce goes out only at the start of the round.** A host that held it earlier could run the round early and have the answer waiting. The round's work is queued beforehand, so the time the Sentry measures excludes the cost of queuing it, about 9 to 10 microseconds on the CPU with the clocks locked (15 to 22 at idle clocks).
- **The Sentry seals only for a later IV.** It refuses any IV not after the last one it sealed for. Two nonces sealed under one key and IV would give away their difference, and with it the means to forge.
- **A queued round must get its nonce.** Its decryption is already waiting on the GPU. If no nonce comes in time, the test seals its own (flag `0x40`). With `--strict`, for a withheld key, it cannot: the round is rung with nothing the GPU can open, which stops the channel. So a Sentry must answer every ready it gets, and runner and Sentry agree the number of rounds at the start.
- **The time can be split up.** The test and the runner stamp each step with the same clock: nonce received, found by the test, doorbell, answer's tag, answer sent. The Sentry reports each part.

Three stages:

1. **On one machine, with the GPU simulated.** `sim/run_live.sh`. Done; see below.
2. **On the GPU's VM, the Sentry as a separate process over the loopback interface.** It measures what the host adds to the GPU's ~2.6 microseconds. Done; see below.
3. **The Sentry on a second VM**, over the private network. Run on December 12; see "The real GPU from another machine".

The same rounds also run over RDMA (`--live-rdma`); see "Over RDMA" below.

**Stage 1, December 12, 2026.** `sim/run_live.sh` builds `sim/sim_live`: the test, unchanged; the simulated GPU, here with real AES-256-GCM (OpenSSL) and the channel's keys; and the runner's network thread. It runs `dblv_live`, which uses libspdm's AES-GCM, against it over UDP on 127.0.0.1. 2,000 rounds: every answer checked, none flagged. A Sentry sealing with the wrong channel's key gets no answer that checks, and the host's run stops at the first round. A host with no Sentry gives up before any round is queued. Times from one run of 5,000 rounds under WSL on a laptop, in microseconds:

| Part | Blocking sockets: fastest | median | Busy-polling: fastest | median |
|---|---|---|---|---|
| The Sentry: nonce sent to answer back | 40.1 | 245.7 | 24.5 | 79.8 |
| The host: nonce received to answer sent | 10.1 | 81.7 | 14.2 | 68.2 |
| Nonce received to the test finding it | 0.10 | 0.48 | 0.05 | 0.21 |
| The simulated GPU | 9.1 | 78.1 | 13.6 | 66.5 |
| Answer's tag to answer sent | 0.28 | 0.79 | 0.28 | 0.61 |

The simulated GPU's time is a thread waking up, nothing like a real GPU's. What carries over is the hand-off between the network thread and the test, both ways under a microsecond, and the loopback's own share, the difference between the first two lines: about 10 microseconds at the fastest with busy-polling, 30 without. Stage 2 measures the same on the real VM.

**Stage 2, December 12, 2026.** On Verda, an RTX PRO 6000 Blackwell (GB202), driver 595.112.07, clocks locked. The Sentry ran the GPU's session through the relay and withheld channel 8's host-to-GPU key; the probe passed. Then the Sentry, as a separate process on the same VM, sent each round's nonce over UDP on 127.0.0.1, with the test's channel waiting. 122,000 live rounds: every answer checked with the Sentry's key, none flagged, no fault. Times in microseconds, by the Sentry's clock from sending the nonce to receiving the answer:

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Blocking sockets | 20,000 | 10.92 | 11.21 | 12.09 | 206.46 |
| Busy-polling at both ends | 100,000 | **4.84** | **5.15** | 6.02 | 234.52 |
| The same, rounds 1 ms apart | 2,000 | 5.10 | 5.36 | 6.21 | 15.75 |
| Busy-polling, first 100 rounds | 100 | 5.85 | 5.89 | 6.09 | 12.28 |

Where the time went, in the busy-polling run:

| Part | Fastest | Median |
|---|---|---|
| The GPU: doorbell to the answer's tag | 2.56 | 3.57 |
| The nonce, from the network thread to the test | 0.06 | 0.09 |
| The test: nonce found to doorbell | 0.07 | 0.08 |
| The answer, from the test to the network | 0.16 | 0.35 |
| The host in all: nonce received to answer sent | 2.98 | 4.12 |
| The loopback and the Sentry's socket calls: the Sentry's time less the host's | 1.69 | 1.91 |

- **The host adds about 0.4 microseconds to the GPU's round,** in the hand-offs and the doorbell: its whole part less the GPU's, at the fastest (2.98 less 2.56). The parts' own fastest times sum to about 0.3. The GPU's own time is the same as on a table of the Sentry's nonces in the same session (2.54 at the fastest, 2.67 at 5%, median 3.57).
- **Busy-polling matters.** With blocking sockets the loopback and socket share was 7.7 microseconds at the fastest, against 1.7.
- **Rounds 1 millisecond apart are as fast,** with the clocks locked.
- **In distance.** 4.84 microseconds of round trip is about 725 m of distance at the speed of light, here with no network at all. It bounds what this host adds before any distance is counted. Stage 3 adds the network.
- The raw records are in `2026-12-12-d/v/` of the records archive, `dblv-records-2026-12.tar.gz`, attached to the repository's [v1.0 release](https://github.com/Bill-Foster-Illinois/dblv-blackwell/releases/tag/v1.0). The session cost about $1.10.

### Over RDMA

`--live-rdma PORT` replaces the UDP messages with RDMA writes, as the design in [`../docs/network-design.md`](../docs/network-design.md) has them. The Sentry, `../sentry/dblv_live --rdma`, connects with the RDMA connection manager; each side registers a small area of its memory, and the hellos carry the address and key. The Sentry writes each sealed nonce straight into the test's mailbox, with the round's number just after it, in one write; the test, already spinning on that number, finds it there. The runner's thread writes each ready and each answer into the Sentry's area, the round's number last, again one write each. There is no receiving on the host: the nonce lands where the test looks. Writes are inline, and one in 32 asks for a completion. With `--warmup N`, the Sentry first sends N RDMA reads of the mailbox, to wake the path (see "Between two machines"). With `--pull`, the host sends nothing: the Sentry reads the ready and the answer from the mailbox itself (see "Pull mode"). Build the runner with `-DWITH_RDMA live_rdma.c -libverbs -lrdmacm`; `../sentry/build.sh` builds `dblv_live_rdma` where the RDMA headers are at hand.

`sim/run_live_rdma.sh` runs the simulated GPU against `dblv_live_rdma` with Linux's software RDMA (`rdma_rxe`) on a dummy interface of its own, `dblv0` at 10.233.0.1. It needs root, the RDMA packages and the `rdma_rxe` module, so it runs on a Linux machine, not under WSL. On the VM of December 12: 2,000 rounds, every answer checked, none flagged; a Sentry sealing with the wrong channel's key gets no answer that checks, and the host stops at round 1.

**On the GPU, December 12, 2026.** Same VM type and driver as stage 2, channel 8's key withheld, probe passed. Software RDMA on `dblv0`. Times in microseconds, by the Sentry's clock:

| Run | Rounds | Checked | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|---|
| UDP, busy-polling, for comparison | 20,000 | 20,000 | 4.87 | 5.16 | 6.06 | 193.46 |
| Software RDMA, rounds 100 µs apart | 100,000 | 100,000 | 8.69 | 8.97 | 9.85 | 1068.37 |
| Software RDMA, rounds 1 ms apart | 2,000 | 2,000 | 9.34 | 9.49 | 10.38 | 245.49 |

| Part, software RDMA run | Fastest | Median |
|---|---|---|
| The GPU: doorbell to the answer's tag | 2.56 | 3.58 |
| The test: nonce found to doorbell | 0.07 | 0.09 |
| The answer, from the test to its RDMA write | 0.17 | 0.35 |
| The host in all: nonce found to answer written | 2.96 | 4.04 |

- **The RDMA path works with the real GPU and the withheld key.** 102,000 rounds, all checked, no fault.
- **Software RDMA is slower than UDP here, as expected.** The kernel handles every write as a packet, at both ends. Its times say nothing about a network card. The GPU's part, 2.56 µs, and the host's, about 0.4, are as before.
- **A real card's RDMA does not reach the guest's memory.** Verda's VM has an SR-IOV function of an NVIDIA ConnectX card (`mlx5`) passed through, with RoCE. Run over it, connections are set up, but no write is ever seen: the VM is an AMD SEV-SNP guest, its memory encrypted, and all device DMA goes through bounce buffers (`SWIOTLB`). The card writes into a bounce buffer, never into the program's pages. NVIDIA's own `ib_write_lat` hangs the same way. For a card, the mailbox must sit in shared, unencrypted pages, or the card must be trusted by the guest (SEV-TIO, TDX Connect). See [`../docs/network-design.md`](../docs/network-design.md).
- **Strict mode did its job.** In the run over the card, round 1's nonce never arrived; the test rang the doorbell with nothing the GPU could open, the channel stopped (Xid 71), and the GPU needed a restart.
- The raw records are in the archive's `2026-12-12-e/` (`r/` the UDP run and the run over the card, `r2/` software RDMA). The session cost about $2.

### Between two machines, December 12, 2026

Two CPU-only VMs on Verda, each with 4 vCPUs of an AMD EPYC 9655 (busy vCPUs measured at 4.0–4.2 GHz) and an SR-IOV function of a ConnectX-6 Dx card at 100 Gbit/s, in FIN-03. Not confidential VMs, so RDMA into ordinary memory works there. The host side ran `sim_live` with the simulated GPU; the Sentry, `dblv_live_rdma`, ran on the other VM and wrote each nonce across Verda's network. 395,000 rounds in all, every answer checked. Round trips in microseconds:

| Path | Fastest | Typical | Measured with |
|---|---|---|---|
| Within one VM: the card turns the write around | 2.4–2.5 | 2.6–2.7 | NVIDIA's `ib_write_lat`, which reports half the round trip; doubled here |
| Between the two VMs, over Verda's network | 9.7 | 13.0–13.5 | The same |
| Live rounds between the VMs, rounds back to back: the network and both cards (the Sentry's time less the host's) | 10.0 | about 12 | `sim_live --gpu-in-place` and `dblv_live_rdma`; 20,000 rounds |

- **Our path adds nothing over NVIDIA's own test.** With traffic flowing, the network and both cards take 10.0 µs at the fastest, against 9.7.
- **Verda's network alone adds about 7 µs to a round trip** (9.7 less 2.5), several times what one cable and one switch would. Each VM sits behind a virtual router, so traffic is probably tunnelled and crosses several switch layers; Verda does not say. RDMA crosses it in hardware: a kernel ping between the VMs takes 74 µs, and one to the gateway 0.3 ms.

**An idle path is slow; a warm-up wakes it.** The Sentry's round trip, with the simulated GPU answering in place:

| Gap before each round | Warm-up reads | Fastest | 5% | Median | Most rounds |
|---|---|---|---|---|---|
| none | — | 11.58 | 12.12 | 13.95 | 12–13 (39%) |
| 10 µs | — | 11.39 | 12.12 | 13.56 | 12–13 (46%) |
| 100 µs | none | 14.82 | 20.28 | 21.03 | 20–21 (41%) |
| 100 µs | 2 | 12.57 | 12.80 | **13.50** | 13–14 (37%) |
| 1 ms | none | 16.47 | 19.35 | 20.93 | 19–20 (26%) |
| 1 ms | 2 | 12.27 | 13.22 | **14.12** | 13–14 (46%) |

- **After 100 µs or more of quiet, a round takes 6–7 µs longer.** Something on the path wakes up: the cards, their PCIe links' power saving, or the switches. Not the CPUs: both sides spin through the gap, at boosted clocks, and the warm-up changes nothing the CPUs do.
- **`dblv_live --rdma --warmup N`** sends N RDMA reads of the host's mailbox just before each nonce, each waited for. A read crosses both cards both ways, needs no host CPU and changes nothing on the host. Two reads bring a round after an idle gap back to the speed of rounds sent back to back. They take about 10 µs each, outside the time measured.
- **One write each way.** The mailbox's round number follows the nonce, so the Sentry sends both in one 52-byte write, and the host sends each ready (28 bytes) and each answer (100 bytes) in one write, the round number last. The change was within the runs' spread: the card sends two small writes back to back. A write that ever landed out of order would give a stale IV or a damaged seal, and the round would be flagged, never accepted.
- **`sim_live --gpu-in-place`** runs the simulated GPU's work in the test's own thread. Without it, waking a GPU thread added 2–3 µs to the host's part. With it, the host's part is 1.35–1.43 µs at the fastest, of which about 1.2 is software AES-GCM standing in for the GPU.

**Where the idle time goes, and how fast the path cools.** The same VMs, later the same day; the simulated GPU answering in place. The network and both cards (the Sentry's round trip less the host's part, round by round), in microseconds:

| Within one VM: Sentry and host side on the same VM, through its own card, no switch | Fastest | 5% | Median |
|---|---|---|---|
| No gap | 2.72 | 2.78 | 2.83 |
| 100 µs gap | 2.79 | 3.83 | 4.08 |
| 1 ms gap | 2.84 | 4.00 | 4.18 |
| 100 µs gap, 2 warm-up reads | 2.70 | 2.77 | 2.81 |

| Between the VMs, by gap | 0 | 10 µs | 20 µs | 30 µs | 50 µs | 70 µs | 100 µs | 200 µs |
|---|---|---|---|---|---|---|---|---|
| 5% | 10.19 | 10.26 | 10.40 | 13.74 | 17.81 | 17.85 | 17.92 | 16.32 |
| Median | 12.16 | 13.38 | 15.30 | 15.72 | 18.44 | 18.51 | 18.54 | 18.51 |

| Between the VMs, 200 µs gap, 2 warm-up reads, then a wait (`--warmup-delay-us`) | 0 | 5 µs | 10 µs | 20 µs | 30 µs | 50 µs | 100 µs |
|---|---|---|---|---|---|---|---|
| 5% | 10.26 | 10.22 | 11.89 | 11.88 | 13.79 | 14.86 | 14.56 |
| Median | 11.67 | 13.37 | 14.90 | 16.46 | 15.88 | 16.07 | 18.46 |

- **An idle card costs about 1.3 µs; the rest is the network.** Within one VM an idle gap adds about 1.3 µs; between the VMs about 6.4 µs. So roughly 1.3 µs is each card waking, and about 4 µs the links, switches or Verda's routing.
- **The path cools fast.** It starts to slow within 10–20 µs of quiet, and is fully cold by about 50 µs: more like a power-saving timer on a link or port than a slow idle state.
- **A warm-up must come straight before the nonce.** Its effect fades within 5–10 µs. Sent at once, it gives the best median of the gap scans, 11.67 µs, better than rounds back to back.

**Bursts.** Five bursts of 1,010 rounds with no gap, each after a few seconds of idle, between the VMs; the first 10 rounds of each set apart:

| Burst | Rounds 11 on: fastest | 5% | Median | The first 10 rounds, in order |
|---|---|---|---|---|
| 1 | 10.11 | 10.22 | 11.68 | 985, 15.2, 10.3, 10.5, 15.2, 13.2, 10.4, 15.9, 10.4, 10.3 |
| 2 | 10.11 | 10.25 | 11.36 | 19.8, 15.2, 10.4, 15.8, 13.1, 10.2, 15.6, 13.1, 10.3, 14.5 |
| 3 | 10.01 | 10.12 | 10.38 | 23.1, 15.0, 17.0, 10.6, 11.9, 17.0, 10.3, 10.2, 19.0, 10.1 |
| 4 | 10.02 | 10.15 | 10.70 | 23.6, 13.3, 10.4, 10.3, 11.2, 14.0, 13.1, 10.2, 14.2, 14.5 |
| 5 | 10.05 | 10.15 | 11.81 | 990, 13.2, 11.9, 16.2, 10.4, 10.2, 13.1, 14.1, 11.7, 16.3 |
| All five, rounds 11 on | **10.01** | **10.17** | 10.92 | |

- **After 10 rounds the path is warm.** The 5% point of each burst lies between 10.12 and 10.25 µs, and the fastest between 10.01 and 10.11. A low percentile of a burst is a steady measure: a Sentry can time a burst of a few hundred rounds, each with its own fresh nonce and IV, and take its 5% point.
- **The first round of a new connection can take about 1 ms,** as in two bursts of five: most likely the card loading the connection's state or its memory map. Rounds 2 to 10 still range from 10 to 19 µs as the path wakes.
- **A burst is short:** 1,010 rounds took about 13 ms.
- In all these figures the simulated GPU's own time is left out; a real GPU adds its 2.6–3.6 µs to each round.

**Under load, and over 14 minutes.** The network and both cards, in microseconds.

| 20,000 rounds, no gap, while `ib_write_bw` moved bulk data between the VMs | Bulk rate | 5% | Median |
|---|---|---|---|
| No load | — | 10.18 | 11.26 |
| Bulk the same way as the nonces | 23.4 Gb/s | 10.26 | 11.02 |
| Bulk the same way as the answers | 23.7 Gb/s | 10.28 | 11.32 |
| Bulk both ways | 44.1 Gb/s | 10.48 | 11.49 |
| No load, after | — | 10.15 | 10.61 |

| 200 bursts of 1,010 rounds, one every 4.3 s for 14 minutes; rounds 11 on of each | Lowest | 5% of bursts | Median burst | 95% of bursts | Highest |
|---|---|---|---|---|---|
| A burst's fastest round | 9.99 | 10.02 | 10.07 | 10.12 | 10.21 |
| A burst's 5% point | **10.14** | **10.17** | **10.20** | **10.25** | **10.36** |
| A burst's median | 10.39 | 10.47 | 11.63 | 12.61 | 13.32 |

- **Bulk traffic barely mattered: at most 0.3 µs on the 5% point.** But the bulk reached only about 24 Gb/s each way, a quarter of the port; Verda seems to cap each virtual function. So this does not show a full link.
- **A burst's 5% point is steady.** Across 200 bursts it stayed within 10.14–10.36 µs, 90% of bursts within 10.17–10.25, and its mean by minute within 10.19–10.23, with no drift. The spread, 0.22 µs, is 33 m of distance at the speed of light; the middle 90%, about 12 m. A threshold a fraction of a microsecond above the usual value would never fail a GPU falsely on this path.
- **A burst's median is not:** 10.4 to 13.3 µs. Use a low percentile, or the fastest round.

**The cards' own time stamps.** `dblv_live --rdma --card-times` (the host takes it up from the Sentry's hello) sends the nonce and the answer as RDMA writes with an immediate value, the round number, so each card stamps the other's arrival and its own write's acknowledgement with its 1 GHz clock. The host reports, in the next round's ready, its card's interval from the nonce's arrival to the answer's acknowledgement; less the Sentry card's interval from the nonce's acknowledgement to the answer's arrival, that is the card-to-card round trip, from each card's clock alone, with no clocks to line up. 60,000 rounds, every answer checked; in microseconds:

| Card-to-card round trip | Fastest | 5% | Median |
|---|---|---|---|
| Between the VMs, rounds back to back | **9.17** | **9.32** | 10.80 |
| Between the VMs, 100 µs gap | 10.13 | 14.55 | 15.57 |
| Within one VM, through its card, back to back | **1.91** | **1.92** | 1.94 |
| Within one VM, 100 µs gap | 2.55 | 2.90 | 3.00 |

- **Almost all of the 10.0 µs is between the cards.** Of the network-and-both-cards time, 9.2–9.3 µs passes card to card; both machines' PCIe and software add about 0.7 µs together. A faster Sentry machine could save a fraction of a microsecond at most.
- **A card turning a write around takes about 1.9 µs; Verda's network adds about 7.3.** A dedicated 50 m link and one switch should add far less.
- **The idle cost is card to card:** about 5 µs between the VMs, about 1 µs within one.
- **These are upper bounds.** They include any delay before a card sends its acknowledgement. Within one VM the spread is 0.03 µs, so that delay looks small. But the Sentry card's own interval sometimes came out negative: the host's card can hold its acknowledgement of the nonce until after the answer has gone, so that interval alone is not a measure.
- **Mapping a card's stamps onto the CPU's clock is rough here.** Reading the card's clock (`ibv_query_rt_values_ex`) takes 1.4 µs in these VMs, a system call, so a mapped stamp is uncertain by about ±0.7 µs. Mapped that way, the host's card receipt to the test seeing the nonce took about 1 µs, and the Sentry's posting and own inbound path about 0.2–0.5 µs.

**Through the kernel's network stack.** The same rounds over UDP between the VMs (`sim_live --address 10.128.16.1`, `dblv_live` without `--rdma`), 60,000 rounds, every answer checked. The network and both machines' network handling, in microseconds:

| Path between the VMs | Fastest | 5% | Median |
|---|---|---|---|
| RDMA, rounds back to back, for comparison | 10.0 | 10.2 | about 11 |
| UDP, both ends busy-polling, no gap | 19.97 | 22.96 | 28.10 |
| UDP, busy-polling, 100 µs gap | 25.28 | 27.84 | 28.93 |
| UDP, blocking sockets, no gap | 21.67 | 25.73 | 30.20 |

- **The kernel's stack doubles the network's time,** even busy-polling: about 10 µs more than RDMA at the fastest, 17 µs at the median.
- **Its spread is far wider.** The 5% point is 3 µs above the fastest round, against 0.2 µs with RDMA, so a threshold would have to be far looser.
- **Busy-polling helps little across a network:** 20.0 against 21.7 at the fastest. The cost is in the stacks, not in waking a thread.
- **The host's own hand-off is not the cost:** the network thread gives the nonce to the test in 0.05 µs.

**Writes, sends and reads.** NVIDIA's `ib_write_lat`, `ib_send_lat` and `ib_read_lat`, 50,000 round trips each, as round trips (write and send report half the round trip, doubled here; a read is one whole round trip), fastest and typical, in microseconds:

| Round trip | Between the VMs, 8 bytes | Between the VMs, 64 bytes | Within one VM, 8 bytes |
|---|---|---|---|
| RDMA write, echoed back | 9.78 / 12.68 | 9.92 / 13.80 | 2.42 / 2.62 |
| Send and receive, echoed back | 9.70 / 13.56 | 9.94 / 13.72 | 2.46 / 2.58 |
| RDMA read, one read | **9.46** / 11.37 | 9.54 / 13.00 | **2.34** / 2.41 |

- **Writes are the right choice for the nonce and the answer.** Sends cost the same, but need receive buffers posted ahead and a completion polled at the far end; a write lands where the other side is already looking.
- **A read is about 0.3 µs faster:** no CPU at the far end takes part. But it cannot carry a round, since the GPU must act on the nonce first; the Sentry would have to read again and again until the answer appeared.
- **A read is a calibration.** One RDMA read of the host's mailbox, with no host CPU, times the network and both cards alone. That is what the warm-up already sends, so a Sentry can time its warm-up reads as a check of the path just before each round.
- **Size hardly matters** from 8 to 64 bytes: 0.1–0.2 µs.

**The cards' port stamps.** These cards also stamp packets at the port in hardware (`ethtool -T eth0`: hardware-transmit, hardware-receive, a PTP clock). `dblv_live --hw-stamps eth0` and `sim_live --hw-stamps eth0` turn them on for UDP live rounds (`live_hwstamp.h`). The Sentry reads its port's departure stamp of the nonce and arrival stamp of the answer; the host reads its port's arrival stamp of the nonce and departure stamp of the answer, and reports that interval in the next READY (`port_ns`). Each interval comes from one card's clock. 30,000 rounds, every answer checked; in microseconds:

| UDP, no gap, 20,000 rounds | Fastest | 5% | Median |
|---|---|---|---|
| The Sentry's software round trip | 23.31 | 26.98 | 31.63 |
| **The Sentry's port: nonce out to answer in** | **17.14** | **19.29** | 24.41 |
| The Sentry's own share: software less port | 5.57 | 6.00 | 7.80 |
| The host's port: nonce in to answer out | 9.39 | 9.77 | 11.74 |
| **The wire alone: Sentry's port less host's port** | **7.34** | **7.55** | 13.32 |

With a 100 µs gap: the Sentry's port 18.87 / 23.09 / 24.31, the wire alone 10.19 / 13.11 / 13.54.

- **Port stamps remove the Sentry's own share exactly:** over UDP 5.6–7.8 µs of its kernel and software. It is on the trusted side, so taking it out of the distance bound is sound.
- **Verda's wire and switches alone take 7.3–7.5 µs of round trip,** as the RDMA card stamps suggested (9.2 card to card, less 1.9 for a card turning a write around).
- **The host's interval cannot come out:** the far side is the attacker's. Here 9.4 µs: its kernel both ways and the simulated GPU.
- **The wire's median is high (13.3) because UDP rounds are slow:** about 30 µs each, so the path idles about 20 µs between packets and starts to cool.
- **RDMA's reliable writes cannot be port-stamped**: their completion marks the far card's acknowledgement. Port stamps and RDMA's fast host side together would take the Sentry sending raw Ethernet or UDP with port stamps, and the host receiving by a kernel bypass (a raw-packet queue, DPDK or AF_XDP). With RDMA the Sentry's own share is only about 0.5–1 µs anyway.

- The records are on the two VMs only, deleted with them; the figures above are from their summaries. The VMs cost $0.062 an hour each.

### Shared pages, for a card in a confidential VM

Built and run on December 12, 2026. `shmem/dblv_shmem.ko` is a small kernel module that gives out shared pages:

| Step | Done by | Action |
|---|---|---|
| 1 | Program | Asks `/dev/dblv_shmem` for the pages (`DBLV_SHMEM_IOCTL_ALLOC`). |
| 2 | Module | Allocates whole pages, zeroed. Where memory encryption is on (SEV-SNP, TDX), makes them shared with `set_memory_decrypted`, and zeroes them again. Returns a dma-buf of them. |
| 3 | Program | Maps the dma-buf, with the encryption bit clear, and uses the mapping as the mailbox (the runner, `--shared-mailbox`) or the Sentry's area (`dblv_live --rdma --shared`). |
| 4 | Program | Registers the dma-buf with the card (`ibv_reg_dmabuf_mr`). The card then reaches the pages at their plain physical address, with no bounce buffer. |
| 5 | Module | When the dma-buf is released, makes the pages private again before freeing them. If that fails, it leaks them rather than return shared pages to the kernel. |

- **Nothing secret goes there.** The mailbox holds sealed nonces and sealed answers. The hypervisor, which can read shared pages, could read them on the wire anyway.
- **The test is unchanged.** It reads and writes the mailbox at the runner's address, as before.
- **Where the module refuses.** A device behind an IOMMU, with a DMA offset, or with DMA operations of its own, gets an error at registration, since the plain physical address would be wrong there. Verda's VM uses bounce buffers and no IOMMU.
- **Software RDMA takes no dma-buf.** So the shared path runs only over a card. `DBLV_CARD_ADDRESS=10.128.16.1 sim/run_live_rdma.sh` adds a third case, the simulated GPU over the card with both sides in shared pages, after the two over software RDMA. It builds and loads the module if needed.
- **On the GPU VM, the card writes the shared pages.** Loaded on Verda's confidential VM (kernel 6.8.0-155, memory encryption on), the module made the mailbox shared, and the Sentry's nonces landed in it: 96 rounds of the simulated GPU over the card worked, which no run over the card had done before.
- **Then round 97 stopped, for a reason the module cannot fix.** RDMA's queues are memory the card writes too: the completion queue, where the card reports finished work. The RDMA library allocates them in the program's own memory, private in this VM, so the card's reports land in bounce buffers and never arrive. The host side posts two writes a round and waits for a report after 192: round 96. The Sentry, in the same VM, failed the same way. The kernel maps those queues itself, and Ubuntu's kernel has no way to give them shared pages. Sending a write needs no report the card writes (the work goes to the card through its doorbell page), so the first 96 rounds ran.
- **The answer is pull mode:** the host's side sends nothing over RDMA, so it needs no completion queue at all.

### Pull mode

`dblv_live_rdma --pull`, December 12, 2026. The Sentry does all the RDMA:

| Step | Sentry | Host's card |
|---|---|---|
| 1 | Reads the mailbox from `ready_seq` on (104 bytes) until round k is queued, then once more, and takes the IV from that read | Answers each read from the shared pages |
| 2 | Writes the sealed nonce and its round number, one write, as before; its clock starts | Places the write in the mailbox, where the test is spinning |
| 3 | Polls the mailbox for the answer: a new read each `--pull-pace-ns` (500) while fewer than `--pull-depth` (16, or the cards' limit) are in flight | Answers the reads |
| 4 | Stops its clock at the first read whose answer opens to its nonce, or carries the round's flags | |

- **The host needs nothing but its card.** The runner accepts the connection, says so, and waits for the test to end (`serve_pull` in `live_link.c`). No completion queue, no network thread at work. The host's stamps give no receipt or send times.
- **Torn reads are caught.** A read of 104 bytes spans two cache lines, and the card may read them at different moments. Up to 156 reads in 20,000 rounds showed round k's number with the last round's answer, in the runs between the two CPU VMs, whose records were not kept. Such an answer does not open, so the Sentry reads again; 64 in a row that do not open fail the round. The ready is read twice for the same reason: the test writes the IV before the number, so a read begun after one that saw the number sees the IV.
- **Safe against a host that answers early.** The clock stops at the read that carries an answer that opens, never at a read that only shows the number.
- **`--pull-connections 2`** opens a second connection, with the runner's agreement (`LIVE_RDMA_PULL_TWO`), for twice the reads in flight. **`--pull-stamps`** has the Sentry's own card stamp the nonce's acknowledgement and each read's arrival, asking nothing of the host.

**Between the two CPU VMs, simulated GPU in place.** Pull costs nothing: fastest 11.73 µs against 11.89 for the usual writes, 5% points 12.40 and 12.11, in 20,000 rounds each, all checked. One read in flight is much slower at the median (26.1 µs against 14.2), since the Sentry then sees the answer only once a round trip. A second connection made no difference here (5% point less the simulated GPU, 10.93 µs against 10.96). These figures rest on that session's summaries: its records went with the VMs. The pull runs in the archive's `2026-12-12-f/cpu-pull/`, later the same day, are other runs.

### The real GPU from another machine, December 12, 2026

The Sentry on a CPU VM, the runner and the RTX PRO 6000 on the confidential GPU VM, channel 8's key withheld, probe passed, clocks locked. Both VMs in FIN-03 on Verda's private network, each with a ConnectX-6 Dx function at 100 Gbit/s. Over RDMA the mailbox was in shared pages and the Sentry pulled; over UDP both cards stamped the packets at the port (the runner's `--hw-stamps`). 210,400 rounds, every answer checked, nothing flagged, no fault. Round trips by the Sentry's clock, in microseconds:

| Run | Rounds | Fastest | 5% | Median |
|---|---|---|---|---|
| UDP in the GPU VM, busy-polling, for comparison | 20,000 | 4.90 | 5.18 | 6.05 |
| UDP across machines, no gap | 20,000 | 33.20 | 37.13 | 40.73 |
| UDP across machines, 100 µs gap | 10,000 | 32.75 | 37.73 | 39.00 |
| **RDMA pull, no gap** | 20,000 | **16.92** | 18.50 | 24.04 |
| RDMA pull, 100 µs gap | 10,000 | 23.23 | 27.11 | 29.60 |
| **RDMA pull, 100 µs gap, 2 warm-up reads** | 10,000 | **16.88** | **17.90** | 21.49 |
| RDMA pull, from the other CPU VM, no gap | 20,000 | 16.82 | 18.30 | 23.62 |
| RDMA pull, from the other CPU VM, 100 µs gap, 2 warm-up reads | 10,000 | **16.77** | 18.23 | 22.10 |
| RDMA pull, two connections, no gap | 20,000 | 16.92 | 18.55 | 23.83 |
| RDMA pull, two connections, 100 µs gap, 2 warm-up reads | 10,000 | 16.97 | 18.38 | 21.57 |
| RDMA pull, the Sentry card's stamps, no gap | 20,000 | 16.90 | 18.30 | 23.19 |

| Part | Fastest | Median |
|---|---|---|
| The GPU: doorbell to the answer's tag | 2.56 | 3.57 |
| The test: nonce found to doorbell | 0.08 | 0.09 |
| UDP: the wire alone, by the port stamps (Sentry's port less host's port) | 11.30 | 17.33 |
| UDP: the host's port, nonce in to answer out | 13.51 | 16.57 |
| UDP: the Sentry's own share, software less port | 4.83 | 7.01 |

- **The real GPU answers a Sentry on another machine, with the key withheld,** over UDP and over RDMA. Pull mode makes RDMA work with the host in a confidential VM, and halves the round trip against UDP.
- **The network is most of the round trip:** 16.9 µs less the GPU's 2.6 leaves about 14.3 µs for the cards, the wire and the polling. The GPU VM sits farther away than the two CPU VMs from each other: its wire alone takes 11.3 µs at the fastest, against 7.3 between the CPU VMs. Both CPU VMs are the same distance from it.
- **More reads in flight did not help.** A second connection raised the reads from 24 a round to 41, with no change: the fastest round is one in which a read arrives just as the answer is ready.
- **Warm-up reads hold the 5% point after a gap:** 17.9 µs with two reads before each nonce, against 27.1 without.
- **The Sentry card's stamps put its own inbound share at about 0.5 µs** (5% point, the answer at its card to the Sentry seeing it), as between the CPU VMs. But the card's clock maps onto the CPU's through one reading that takes 1.4 µs, so each value is uncertain by ±0.7 µs: too loose to subtract from a distance bound. RDMA writes get no departure stamp, so the posting share is not measured at all.
- **The UDP host is slow in a confidential VM:** 13.5 µs at its port, against 9.4 in an ordinary VM, as each packet passes through bounce buffers.
- **The distance bound from these:** 16.77 µs is 2.5 km at 150 m/µs; less the GPU's floor of 2.56 µs, 2.13 km. From the first CPU VM, 16.88 µs gives 2.15 km.
- **Not covered:** a Sentry in a confidential VM over a card. Its own completion queue fails as the host's did. The Sentry need not run in one.
- The raw records are in the archive's `2026-12-12-f/` (`gpu/` the host's logs and records, `sentry-a/` and `sentry-b/` the Sentry's on each CPU VM, `cpu-pull/` the pull runs between the CPU VMs). The GPU VM ran about 4.4 hours at $3.291 an hour, much of it idle between tests.

On a GPU, with the card's address:

```bash
make -C shmem && sudo insmod shmem/dblv_shmem.ko
sudo ./dblv_gate_rdma --mode doorbell --live-rdma 2326 --live-address 10.128.16.1 --shared-mailbox --strict --channel-index 0 --no-barrier --cpu 3 --link-cpu 5 --out live.csv
# The Sentry on another machine, pulling:
~/dblv-build/sentry/dblv_live_rdma /root/dblv-key 8 --pull --host 10.128.16.1 --rounds 10000 --gap-us 100 --warmup 2 --cpu 2 --out live-sentry.csv
```

On a GPU, start the runner first. It waits for the Sentry's hello, then queues nothing until the Sentry is there:

```bash
sudo ./dblv_gate --mode doorbell --live 2325 --strict --channel-index 0 --no-barrier --cpu 3 --link-cpu 5 --busy-poll --out live.csv
sudo ~/dblv-build/sentry/dblv_live /root/dblv-key 8 --rounds 100000 --gap-us 100 --busy-poll --cpu 7 --out live-sentry.csv
```

Over RDMA, on an address with an RDMA device (here the software one of `sim/run_live_rdma.sh`):

```bash
gcc -O2 -Wall -Wextra -Werror -DWITH_RDMA -o dblv_gate_rdma dblv_gate.c live_link.c live_rdma.c -libverbs -lrdmacm -lpthread
sudo ./dblv_gate_rdma --mode doorbell --live-rdma 2326 --live-address 10.233.0.1 --strict --channel-index 0 --no-barrier --cpu 3 --link-cpu 5 --out live.csv
sudo ~/dblv-build/sentry/dblv_live_rdma /root/dblv-key 8 --rdma --host 10.233.0.1 --rounds 100000 --gap-us 100 --cpu 7 --out live-sentry.csv
```

## Steps 1 and 4 on a GPU, December 20, 2026

On Verda, an ordinary (not confidential) VM with an RTX PRO 6000 Blackwell Server Edition (GB202), NVIDIA driver 580.196.07, Ubuntu 24.04, the driver tree patched fresh by `apply_to_driver.py` (it applied to this release without change). Clocks locked, with persistence mode on; pinned to CPU 3; 100 µs before each doorbell. Every round ran, none was flagged, and the kernel logged no fault. The new hook held the doorbell on every round.

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Step 4, `--no-barrier` | 1,000,000 | **2.70** | **2.84** | 3.73 | 214.86 |
| Step 4, `--no-barrier`, 100,000 | 100,000 | 2.70 | 2.84 | 3.73 | 55.73 |
| Step 4, with the flush between the copies | 100,000 | 2.87 | 3.00 | 3.90 | 72.28 |
| Step 4, GPU-to-CPU channel, `--no-barrier` | 100,000 | 2.67 | 2.81 | 3.71 | 103.10 |
| Step 4, with marker: the marker | 100,000 | 1.88 | 1.99 | 2.89 | 17.94 |
| Step 4, with marker: the answer | 100,000 | 3.10 | 3.21 | 4.12 | 27.27 |
| Step 4 at idle clocks, `--no-barrier` | 1,000,000 | 8.26 | 8.46 | 10.92 | 869.03 |
| Step 1, gate opened to marker | 100,000 | 0.74 | 0.78 | 0.92 | 44.28 |
| Step 1, gate opened to copy out | 100,000 | 1.80 | 1.98 | 2.13 | 44.28 |

Times in microseconds, by the test's clock. Queuing a step-4 round took 0.48 µs. The driver's own host test (`--stock`) passed.

- **The sealed round is faster than the plain one.** Step 3 took 2.27 µs at the fastest (the seventh check); step 4, the same round with plain copies, 2.70. So AES-GCM costs the copy engine nothing measurable, and the GPU's time is the doorbell and the trips across PCIe. A likely reason for the difference, not checked: in Confidential Computing mode the work launch decrypts the round's work into the GPU's own memory, so the GPU reads it locally after the doorbell; the ordinary launch leaves it in host memory.
- **Step 1 is the fastest, and cannot be used.** A GPU already running and polling host memory finishes the copies about 1 µs sooner than after a doorbell. In Confidential Computing mode that plain read of host memory faults.
- **Lock the clocks with persistence mode on.** Without `nvidia-smi -pm 1` the lock was lost as soon as `nvidia-smi` exited, and the first runs went at idle clocks (the 8.26 row). The test's own hold on the GPU comes only after its first run.
- **Live rounds, simulated, over the cards' RDMA.** A second ordinary GPU VM ran the Sentry (`dblv_live_rdma --plain`) against `sim_live --plain --gpu-in-place`: 20,000 rounds each, every answer its nonce, 15.58 µs at the fastest back to back and 21.05 µs with 100 µs between rounds. The two VMs sat further apart than the CPU VMs of December 12 (an echoed RDMA write took 13.56 µs at the fastest, against 9.78), so the live round with the real GPU was not run.
- The records are kept outside the repository, for a later release. The session cost about $3.30.

## Step 3 on a GPU

On Verda, December 11, 2026: an RTX PRO 6000 Blackwell Server Edition (GB202), Confidential Computing on, driver 595.112.07, in a confidential VM (AMD SEV-SNP). Every queued round waited for the doorbell, and every answer decrypted to its nonce. Nothing faulted.

Times are from the CPU's doorbell write until the answer's tag appears in host memory, in microseconds. For a distance bound the fastest rounds matter, not the median. The first round of each test call is left out of this table; see below. In this session a call was at most 64 rounds.

| Run | Rounds | Fastest | 0.1% | 1% | 5% | Median |
|---|---|---|---|---|---|---|
| CPU-to-GPU channel, no marker | 100,000 | **7.27** | 7.50 | 7.56 | **7.62** | 9.91 |
| GPU-to-CPU channel, no marker | 100,000 | 9.61 | 9.81 | 9.86 | 9.92 | 12.21 |
| CPU-to-GPU, with marker: the marker | 100,000 | 4.19 | 4.27 | 4.32 | 4.40 | 6.69 |
| CPU-to-GPU, with marker: the answer | 100,000 | 8.23 | 8.32 | 8.37 | 8.46 | 10.74 |
| The same, first 1,000 rounds of the session | 1,000 | 8.31 | 8.32 | 8.37 | 8.46 | 10.77 |
| The same, 10 microseconds before each doorbell | 2,000 | 8.30 | 8.34 | 8.39 | 8.48 | 10.79 |
| The same, 10 milliseconds before each doorbell | 2,000 | 8.32 | 8.38 | 8.62 | 8.69 | 10.99 |
| The same, after one round queued for a minute | 1,000 | 8.39 | 8.39 | 8.47 | 8.70 | 10.98 |

What the runs show:

- **The fastest rounds are not flukes.** The 5% point is 0.2 to 0.37 microseconds above the fastest in every run. About 9% of all rounds came within 0.5 microseconds of the fastest. A Sentry that takes the fastest of a few dozen rounds lands near the floor.
- **Where the time goes.** About 4.2 microseconds from the doorbell to the GPU's first encrypted write landing in host memory: the marker. Then 3 to 4 microseconds more to decrypt the nonce and encrypt the answer. The marker itself costs about 1 microsecond.
- **The spread is in the start, not in the cipher work.** The median is about 2.5 microseconds above the fastest, for the marker and for the answer alike. So it arises before the first encryption, as the channel starts after the doorbell. Its cause is not known.
- **The CPU-to-GPU channel is faster,** by about 2.3 microseconds.
- **The time before the doorbell does not matter, up to 10 milliseconds.** A round queued for a whole minute still waited for its doorbell, and then took 16.36 microseconds, the cost of a first round (below). The rounds after it were as fast as ever.
- **Queuing a round takes the CPU about 22 microseconds.** In use it happens while waiting for the next nonce, so it is not part of the turnaround.
- **In distance.** At the speed of light, 7.27 microseconds is about 1.09 km, and 7.62 about 1.14 km. That covers the GPU's side: two crossings of PCIe, the channel's start, the decryption and encryption, and the CPU's polling. It does not cover a network card or the network.
- **The clock.** The VM used `kvm-clock`. A clock read there costs 22.6 nanoseconds, a fine enough step.

**The first round of each test call is slow.** In this session the test allocated fresh buffers for each call of up to 64 rounds. It now sets them up once for a whole run, which is one call, so only a run's first round is slow. The 1,563 rounds that opened a call in the 100,000-round run never took less than 10.67 microseconds; their median was 13.19. Single rounds, each in a run of its own, took 15.92 to 18.65 microseconds with 2 seconds between them (20 runs), and 14.59 to 18.77 with 10 seconds between them (10 runs). Within one run, after its first round, rounds 1 second apart took 10.96 to 11.55 microseconds (19 rounds). That is no slower than usual, but none of them came near the fastest. Since only about 9% of rounds with a marker do, 19 rounds that all miss would happen by chance about one time in six. So whether a long gap loses the fastest path is not settled.

**One round not understood, then repeated.** The very first round of the session, straight after the modules were loaded, took 6.38 microseconds with the marker at 4.97, faster than any of the other 306,051. It did not recur in the 30 single rounds above, nor in any round that opened a call. Later the same night it did recur, after a restart: see the fourth check below.

### The fourth check: Sentry-keyed channels, flushes, kept buffers, gaps

On Verda, December 11, 2026, later the same night, the same kind of GPU, after a Sentry had run the GPU's session through the relay. 411,516 rounds, none flagged, no fault. Times in microseconds, as above.

| Run | Rounds | Fastest | 1% | 5% | Median |
|---|---|---|---|---|---|
| CPU-to-GPU, no marker | 100,000 | 7.46 | 7.57 | 7.63 | 9.92 |
| The same, `--no-barrier` | 100,000 | **7.00** | 7.12 | **7.18** | 9.48 |
| With marker: the marker | 100,000 | 4.42 | 4.54 | 4.60 | 6.90 |
| With marker: the answer | 100,000 | 8.53 | 8.67 | 8.73 | 11.03 |
| With marker, `--no-barrier`: the answer | 100,000 | 8.09 | 8.22 | 8.28 | 10.57 |
| No marker, rounds 100 microseconds apart | 200 | 7.56 | 7.57 | 7.61 | 9.91 |
| No marker, rounds **1 second** apart | 200 | 7.93 | 8.58 | 9.89 | 9.97 |

- **`--no-barrier` saves about 0.45 microseconds,** at every point of the distribution. Without the flushes after the marker and after the decryption, every answer still decrypted to its nonce.
- **Long gaps lose the fast rounds.** With rounds 100 microseconds apart, 18% came in under 8.5 microseconds; with rounds 1 second apart, 1%, two of 200. That is far beyond chance. So a Sentry should send its challenges close together, or the host should lock the GPU's clocks: the fifth check shows that locked clocks remove the gap penalty.
- **Kept buffers work.** Ten single-round runs, each its own process, 5 seconds apart, took 8.34 to 10.05 microseconds, median 9.94. In the third try, with buffers set up afresh for each run, they took 15.92 to 18.65.
- **Sentry-keyed channels are no slower.** The figures match those of the third try, when the driver had run the session.

**The first rounds after the driver loads.** Straight after a load with the Sentry's session, the first round took 25.82 microseconds. After a restart with the driver's own session, the first round took 6.54, as in the third try (6.38), and two more single-round runs, 3 seconds apart, took **4.39 and 4.45**, their markers 2.92 and 3.00. Queuing those rounds took the CPU 11.5 to 14.8 microseconds, against about 22 otherwise. A 100-round run straight after ended it: its fastest was 8.70 with the marker, and later single rounds took 7.91 and 10.43. So the GPU can answer in under 4.5 microseconds, in a state that seemed to last only until the first longer run. The fifth check found the state: the GPU's clocks, before it idles down.

### The fifth check: the GPU's clocks

On Verda, December 12, 2026, the same kind of GPU, with the driver's own session. Each round now also records the hardware channel, runlist, copy engine, pool index and queue slot it used.

**Not the channel.** Every round, fast or slow, ran on the same hardware channel (1) and copy engine (4). The driver's pool for these rounds holds two channels, both on that engine. At idle clocks their fastest rounds over 1,000 each were 7.48 and 7.44 microseconds.

**Time since the driver loaded.** After a restart, one single round every half second: from the first, 3.2 seconds after the load began, until 13.3 seconds, the answers took 4.11 to 4.43 microseconds (the first, 6.33). At 13.8 seconds they jumped to 8.7 microseconds and above, and stayed there for the rest of the minute. Queuing a round, which includes the GPU running the driver's launch work, slowed at the same moment, from about 15 to about 26 microseconds.

**The GPU's idle clocks.** By then the GPU was in performance state P8: graphics 180 MHz and memory 405 MHz, against maxima of 2,430 and 12,481. Rounds of 16 bytes are too little work to raise them. At idle clocks the times also fall into steps: answers near 8.7, 11.1, 14.5 and 16.0 microseconds.

**With the clocks locked.** `nvidia-smi -lgc 2430,2430` and `nvidia-smi -lmc 12481,12481` put the GPU in P0; Confidential Computing mode allowed both. Then:

| Run | Rounds | Fastest | 1% | 5% | Median | 99% |
|---|---|---|---|---|---|---|
| Idle clocks, CPU-to-GPU, no marker | 1,000 | 7.48 | 7.55 | 7.60 | 9.92 | 14.83 |
| Locked, CPU-to-GPU, no marker | 100,000 | 2.71 | 2.80 | 2.84 | 3.73 | 4.50 |
| Locked, CPU-to-GPU, `--no-barrier` | 100,000 | **2.56** | 2.64 | **2.68** | **3.57** | 4.23 |
| Locked, GPU-to-CPU, `--no-barrier` | 100,000 | 3.29 | 3.39 | 3.43 | 4.32 | 4.45 |
| Locked, with marker: the marker | 1,000 | 1.78 | 1.79 | 1.85 | 2.73 | 3.38 |
| Locked, with marker: the answer | 1,000 | 3.18 | 3.19 | 3.23 | 4.12 | 4.79 |
| Locked, rounds 1 second apart | 30 | 3.71 | | 3.72 | 3.77 | |

- **A third of the time.** 2.56 microseconds is about 380 m at the speed of light, against 1.05 km at idle clocks. As before, that is the GPU's side only.
- **Gaps no longer matter.** Rounds 1 second apart are as fast as the rest. The earlier gap penalty, and the fast first rounds after a load, were both the GPU idling down.
- **Locking the clocks is the host's choice.** A host that leaves them unlocked only makes its GPU look farther away, never nearer.
- 305,063 rounds were recorded, with no fault and no flag. The raw times are in the archive's `2026-12-12-a/m/`.

### The sixth check: the Sentry's nonces

On Verda, December 12, 2026, the same kind of GPU, driver 595.112.07. The Sentry ran the GPU's session through the relay and wrote the export master key to a file (`--key-out`, a test-only step). Clocks locked as in the fifth check. Each run below used channel 0 of the CPU-to-GPU pool (`--channel-index 0`): hardware channel 1, copy engine 4.

**The Sentry found the channel.** From 16 rounds on the test's own nonces, `dblv_nonce find` named the channel's place in the seed chain: 8. That is, eight copy-engine channels had been keyed before it. It was 8 again after a restart with a new session. With channel 8's keys, all 16 nonces opened to the nonces the records held, and all 16 answers opened to them too.

**The GPU opened the Sentry's nonces.** `dblv_nonce prepare` sealed 250,000 fresh nonces for the channel's next IVs. The test passed them to the GPU unopened. Every answer checked with the Sentry's GPU-to-host key, and no nonce was used twice. No round was flagged, and nothing faulted.

Times are from the CPU's doorbell write until the answer's tag appears in host memory, in microseconds.

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Sentry's nonces, `--no-barrier` | 100,000 | **2.54** | **2.67** | 3.56 | 66.42 |
| Sentry's nonces, with marker: the answer | 100,000 | 3.10 | 3.24 | 4.15 | 145.17 |
| Test's own nonces, `--no-barrier` | 100,000 | **2.54** | **2.67** | 3.56 | 491.45 |
| Single round, Sentry's nonce | 1 | 4.09 | 4.09 | 4.09 | 4.09 |

The same runs, counting only their first 100 rounds:

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Sentry's nonces, `--no-barrier` | 100 | 2.66 | 2.92 | 3.61 | 4.09 |
| Sentry's nonces, with marker: the answer | 100 | 3.19 | 3.26 | 4.16 | 6.45 |
| Test's own nonces, `--no-barrier` | 100 | 2.64 | 2.68 | 3.56 | 3.67 |

- **The Sentry's seal costs the round nothing.** With the Sentry's nonces and with the test's own, the fastest, 5% and median are the same to 10 nanoseconds. In the marker run the marker arrived after 1.71 microseconds at the fastest.
- **A few rounds in 100,000 are very slow:** 66 to 491 microseconds. They are most likely the CPU interrupted while it polls; that was not recorded. A poll reads the memory before the clock, so an interruption can only make a round look slower. In the first 100 rounds of each run, the slowest was within 0.6 microseconds of the median, but for one round of 6.45 in the marker run.
- **100 rounds come close to the floor.** Their fastest was 0.09 to 0.12 microseconds above that of 100,000, about 18 m at the speed of light.
- **First try: the IVs rotated every 498 messages.** In the first session the driver was loaded with its built-in tests on and the rotation limit as they set it. After 382 rounds on the Sentry's nonces, the channel's counter went from 499 back to 1, and a rotation count in bytes 4 to 7 went up. The table had nothing for those IVs, so the remaining 99,618 rounds of that run used the test's own nonces, each flagged `0x40` as designed. All of them checked, with channel 8's keys and the IVs as recorded: the rotation kept the key. `load.sh --gate-test` now sets the limit a driver without its tests has. With it, all rounds above used the Sentry's nonces.
- The raw records are in the archive's `2026-12-12-b/`: `m/` for the first session, `m3/` for the second. The session cost about $1.64.

### The seventh check: the key withheld from the host

On Verda, December 12, 2026, the same kind of GPU, driver 595.112.07, clocks locked. The Sentry ran the GPU's session through the relay and gave the host's driver a key package withholding channel 8's host-to-GPU key (`sentry_nv_test --withhold-channel 8`; see `../spdm-relay`, "Every key but one"). Each run used channel 0 of the CPU-to-GPU pool.

**The GPU started without the host holding the key.** The driver took the package: 14 labelled keys, and no export master key. As it keyed its channels, its log named the one that got the filler: hardware channel 1 on runlist 13, place 8 in the seed chain. That is the test's channel.

**The probe.** Four probe rounds, with nothing decrypted. All four markers opened with channel 8's GPU-to-host key, so the rounds ran on channel 8. The host's own seal of a test nonce opened with the filler, and not with channel 8's host-to-GPU key, so the host does not hold that key. The marker came 2.63 microseconds after the doorbell at the fastest.

**The rounds.** `dblv_nonce prepare-fresh` sealed 250,000 nonces for channel 8 from IV counter 1, with no calibration run. Every run was strict: no round could fall back to a nonce of the host's. All 200,001 rounds used the Sentry's nonces, every answer checked with the Sentry's GPU-to-host key, and none was flagged. Nothing faulted.

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Sentry's nonces, `--no-barrier` | 100,000 | **2.27** | **2.41** | 3.32 | 18.84 |
| Sentry's nonces, with marker: the answer | 100,000 | 2.82 | 2.97 | 3.85 | 304.95 |
| Single round | 1 | 3.93 | 3.93 | 3.93 | 3.93 |

The same runs, counting only their first 100 rounds:

| Run | Rounds | Fastest | 5% | Median | Max |
|---|---|---|---|---|---|
| Sentry's nonces, `--no-barrier` | 100 | 2.38 | 2.64 | 3.34 | 10.49 |
| Sentry's nonces, with marker: the answer | 100 | 2.95 | 3.25 | 3.88 | 4.28 |

- **About 0.25 microseconds faster than the sixth check,** at the fastest, the 5% point and the median alike. The test was the same; the VM was new. A different machine in the same pool is the likely cause. Until it repeats, take 2.3 to 2.5 microseconds as the range.
- **In the marker run the marker arrived after 1.54 microseconds at the fastest.**
- The raw records are in the archive's `2026-12-12-c/w/`. The session cost about $1.65.

## Files

| File | Role |
|---|---|
| `uvm_dblv_gate_test.c` | The test. It is added to NVIDIA's open `nvidia-uvm` kernel module. |
| `uvm_dblv_gate_ioctl.h` | The call between the test and the runner. Shared by both. |
| `apply_to_driver.py` | Adds the test to a driver source tree, and the two doorbell hooks (step 3's in the work launch, step 4's in the ordinary launch) to `uvm_channel.c` and `uvm_channel.h`. Checks the tree first and writes nothing if it differs from what the code expects. |
| `dblv_gate.c` | The runner. Calls the test, writes a CSV, prints a summary. |
| `build.sh` | Fetches the driver source, adds the test, builds the modules and the runner. |
| `load.sh` | Swaps the running modules for the patched build, until the next reboot. |
| `sim/` | A simulated GPU and thirty-eight scenarios that run the test file in user space. Needs only `gcc`. Run it with `bash sim/run_sim.sh`. `sim/run_live.sh` runs live rounds against `../sentry/dblv_live` over UDP; it also needs OpenSSL's development files. `sim/run_live_rdma.sh` runs them over software RDMA, as root on Linux. |
| `live_proto.h`, `live_link.c`, `live_link.h` | Live rounds: the messages between the Sentry and the runner, and the runner's network thread. |
| `live_hwstamp.h` | Hardware port stamps for UDP live rounds (`--hw-stamps`), header-only. |
| `live_rdma.c`, `live_rdma.h` | Live rounds over RDMA: setting up the connection and the registered memory, inline RDMA writes, and the reads of pull mode. Used by the runner and the Sentry when built with `-DWITH_RDMA`. Also maps shared pages from `shmem/` and registers them by their dma-buf. |
| `shmem/` | `dblv_shmem.ko`: shared, unencrypted pages as a dma-buf, for a card to write by RDMA in a confidential VM. `make` builds it for the running kernel. See "Shared pages" above. |
| `../sentry/dblv_live.c` | The Sentry's end of live rounds. Built by `../sentry/build.sh`. |
| `../sentry/dblv_nonce.c` | The Sentry's half of the nonce: finds the channel's keys, seals nonces, checks the answers. Built by `../sentry/build.sh`. |

## What the machine needs

- **A GPU the open driver supports**, Turing or later. An A100, an H100, or an RTX 20-series card or later.
- **Root, and the right to load kernel modules.** A virtual machine with the whole GPU passed through is enough. A container is not.
- **An NVIDIA driver already installed**, any recent release. The build uses the same release of the open source, so that the firmware files and `nvidia-smi` match.
- **Secure Boot off**, or a way to sign modules. An unsigned module is refused when Secure Boot is on.
- **Tools.** `git`, `make`, `gcc`, `python3`, and the headers of the running kernel.

## How to run it

```bash
./build.sh
sudo ./load.sh driver-src-<release>
sudo ./dblv_gate --stock --mode both --rounds 1000 --out rounds.csv
```

`--stock` first runs the driver's own host test, which parks a channel on a semaphore for 10 ms. If that fails, nothing else here will work. Never use `--stock` in Confidential Computing mode: that test writes host memory in the clear, and the GPU faults until the next reboot. The runner asks the driver which mode is on, and refuses.

In Confidential Computing mode, step 3, one round first. A fault there costs a reboot. Load the modules with `--gate-test` (see `../spdm-relay/load.sh`), as the first driver after a start.

```bash
sudo ./dblv_gate --mode doorbell-both --rounds 1 --out cc-first.csv
sudo ./dblv_gate --mode doorbell-both --rounds 1000 --out cc-1000.csv
sudo ./dblv_gate --mode doorbell-both --rounds 100000 --cpu 3 --out cc-doorbell.csv
sudo ./dblv_gate --mode doorbell --rounds 100000 --cpu 3 --no-barrier --out cc-doorbell-nobar.csv
# Lock the clocks first, for the fastest rounds (the GPU's own maxima, from nvidia-smi -q -d CLOCK):
sudo nvidia-smi -lgc 2430,2430
sudo nvidia-smi -lmc 12481,12481
# One channel of the driver's pool, by its index:
sudo ./dblv_gate --mode doorbell --rounds 1000 --cpu 3 --channel-index 1 --out cc-chan1.csv
sudo ./dblv_gate --mode doorbell --rounds 100000 --cpu 3 --channel gpu-to-cpu --out cc-doorbell-g2c.csv
```

Do not run step 2 (`--mode secure`, `secure-both`) on a GPU: its gate faults.

With the Sentry's nonces. The Sentry ran the session with `--key-out /root/dblv-key` added to the command line in `../spdm-relay`, step 5:

```bash
sudo ./dblv_gate --mode doorbell --rounds 16 --channel-index 0 --crypto-out calib.bin --out calib.csv
sudo ~/dblv-build/sentry/dblv_nonce prepare /root/dblv-key calib.bin 100000 table.bin secrets.bin
sudo ./dblv_gate --mode doorbell --rounds 100000 --cpu 3 --channel-index 0 --no-barrier \
    --sentry-nonces table.bin --crypto-out sentry.bin --out sentry.csv
sudo ~/dblv-build/sentry/dblv_nonce check /root/dblv-key secrets.bin sentry.bin
```

`~/dblv-build/sentry/dblv_nonce find /root/dblv-key calib.bin` names the channel without sealing anything.

With channel 8's host-to-GPU key withheld from the host: the Sentry adds `--withhold-channel 8` in place of `--give-host-key`, and then

```bash
sudo ./dblv_gate --mode doorbell-both --probe --rounds 4 --channel-index 0 --crypto-out probe.bin --out probe.csv
sudo ~/dblv-build/sentry/dblv_nonce probe /root/dblv-key 8 probe.bin
sudo ~/dblv-build/sentry/dblv_nonce prepare-fresh /root/dblv-key 8 250000 table.bin secrets.bin
sudo ./dblv_gate --mode doorbell --rounds 100000 --cpu 3 --channel-index 0 --no-barrier --strict \
    --sentry-nonces table.bin --crypto-out sentry.bin --out sentry.csv
sudo ~/dblv-build/sentry/dblv_nonce check /root/dblv-key secrets.bin sentry.bin
```

Send no nonce if the probe does not pass.

Then the measurements:

```bash
# Timings, pinned to one CPU.
sudo ./dblv_gate --mode both --rounds 100000 --cpu 3 --out both.csv

# Does the wake time depend on how long the GPU was parked?
sudo ./dblv_gate --mode both --rounds 2000 --park-us 10      --out park-10us.csv
sudo ./dblv_gate --mode both --rounds 2000 --park-us 10000   --out park-10ms.csv
sudo ./dblv_gate --mode both --rounds 50   --park-us 1000000 --out park-1s.csv

# Is there a time limit on waiting? Run this last. One round, parked for 10 minutes.
sudo ./dblv_gate --mode gate --rounds 1 --park-us 600000000 --timeout-ms 60000
```

Step 4, without Confidential Computing, on an ordinary GPU VM (the driver tree patched fresh, so that it has the second hook). One round first, then the floor to compare with step 3's:

```bash
sudo nvidia-smi -pm 1     # persistence mode: without it the clock lock is lost when nvidia-smi exits
sudo nvidia-smi -lgc 2430,2430 && sudo nvidia-smi -lmc 12481,12481      # the GPU's maxima, as for step 3
sudo ./dblv_gate --mode plain-doorbell-both --rounds 1 --out plain-first.csv
sudo ./dblv_gate --mode plain-doorbell --rounds 1000000 --cpu 3 --no-barrier --out plain-doorbell.csv
```

Live, the Sentry on another ordinary VM over the cards' RDMA. Ordinary memory, so no shared pages and no pull mode are needed; `--plain` on the Sentry in place of the key and channel:

```bash
# On the GPU VM (10.0.0.2 here: its card's address):
gcc -O2 -Wall -Wextra -Werror -DWITH_RDMA -o dblv_gate_rdma dblv_gate.c live_link.c live_rdma.c -libverbs -lrdmacm -lpthread
sudo ./dblv_gate_rdma --mode plain-doorbell --live-rdma 2326 --live-address 10.0.0.2 --no-barrier --cpu 3 --link-cpu 5 --out plain-live.csv
# On the Sentry's VM:
~/dblv-build/sentry/dblv_live_rdma --plain --rdma --host 10.0.0.2 --rounds 100000 --gap-us 100 --cpu 2 --out plain-live-sentry.csv
```

`sim/run_live.sh` runs the same pair, simulated, over UDP on one machine (`sim_live --plain` and `dblv_live --plain`).

The test keeps its buffers, and a hold on the GPU, from one run to the next. To free them without unloading anything:

```bash
sudo ./dblv_gate --release
```

To put the machine's own modules back, which frees them too:

```bash
sudo ./load.sh --restore
```

## Reading the output

| Line | Meaning |
|---|---|
| `submit to parked` | From submitting the work until the GPU reports that it reached the gate. This is the cost that pre-staging removes from each round. |
| `gate open to marker` | From the CPU's write to B until C appears. The bare wake time of the gate. |
| `gate open to copy out` | From the CPU's write to B until the nonce appears in the output buffer. The gate plus the copy-engine round. |
| `submit to encrypted 'parked'` | Step 2's `submit to parked`. The GPU's report is an encryption, so it is a little later. |
| `gate open to encrypted marker` | Step 2. From the CPU's write to B until the marker's tag appears: the gate plus one small encryption. |
| `gate open to encrypted answer` | Step 2. From the CPU's write to B until the answer's tag appears: the gate, a decryption, an encryption, and the wait for both to reach memory. |
| `by channel` | Step 3. For each hardware channel the rounds ran on: its pool index, copy engine and runlist, and the fastest, 5% and median answer. The CSV has the same, and the queue slot, for every round. |
| `queuing the round` | Step 3. How long ending the push took on the CPU: encrypting the work, and the work launch channel queuing it. Not part of a round's turnaround. |
| `doorbell to encrypted marker` | Step 3. From the CPU's doorbell write until the marker's tag appears: the GPU starting the channel, plus one small encryption. |
| `doorbell to encrypted answer` | Step 3. From the CPU's doorbell write until the answer's tag appears: the start, a decryption, an encryption, and the wait for both to reach memory. The figure that matters. |
| `the Sentry's nonces` | With `--sentry-nonces`: how many entries the table has, and the IV counter of the first. |
| `rounds on the Sentry's nonces` | How many rounds used the Sentry's nonce, and how many the test's own for want of one. |

The minimum is the figure that matters for a distance bound. The times include one clock read, about 20 to 40 nanoseconds, and the CPU's polling step. Each poll reads the memory first and the clock second. An interrupt between the two can then only make a time longer, the safe direction for a bound.

Flags in the CSV:

| Flag | Meaning |
|---|---|
| `0x1` | The gate did not hold. The GPU passed it before it was opened. For step 3: the round ran before the doorbell. |
| `0x2` | The GPU never reported reaching the gate. |
| `0x4` | The GPU did not finish after the gate was opened. |
| `0x8` | The data copied out is not the nonce. For step 2: the answer decrypts, but not to the nonce. |
| `0x10` | Steps 2 and 3: the CPU could not decrypt one of the GPU's writes. Its tag did not check. |
| `0x20` | Step 3: the driver rang the doorbell itself. The hook is missing, or this release launches work another way. |
| `0x40` | `--sentry-nonces`: the table had no nonce for the round's IV, so the test used its own. Its answer is checked as usual. |
| `0x80` | `--strict`: the table had no nonce for the round's IV. Nothing was decrypted, and the run ended. |

## What has been checked

- **The interfaces.** Every driver function the test calls was read in the source of release 620.85.02. For step 3, the work launch in `uvm_channel.c` was also read in releases 595.112.07 and 580.126.09. In all three, a confidential-mode push on a copy-engine channel is launched through the work launch channel, which rings the doorbell from the GPU as its last step. That ring is what the hook holds back.
- **The installer.** The logic of `apply_to_driver.py` was run on that release's files. It finds every anchor and constant, adds a line or a few to each of four driver files, and the doorbell hook, and changes nothing on a second run. It has since been run on full checkouts of releases 620.85.02, 595.112.07 and 580.126.09, with the same result. The hook writes the doorbell token as each release's own work launch writes it: 620 reads it through a helper function, the two older releases from a field.
- **The logic.** `sim/run_sim.sh` compiles the test file with warnings as errors and runs it against a simulated GPU. All thirty-eight scenarios pass. Step 1's eight: a GPU that behaves, a gate that does not hold, a GPU that never starts, one that sticks at the gate, a copy that damages the data, and bad arguments. Step 2's eight: a GPU that behaves on each kind of channel, a gate that does not hold, a GPU that decrypts with the wrong IV, an answer damaged after encryption, recovery, the plain modes refused, and a GPU that may not even read the gate word. As on the real GPU, any plain write to host memory in that mode is a fault. Step 3's nine: a GPU that behaves on each kind of channel, work that starts before the doorbell, a GPU that ignores the doorbell, a driver that does not hold it back, a wrong IV, a damaged answer, combinations refused, and recovery. In the simulator, as in the driver, a confidential-mode push waits for its doorbell, and the work launch rings it unless the hook holds it back. Three more cover a whole run as one call: a run of 200 rounds sets up the same buffers as a run of one, Ctrl-C ends a run between rounds with the finished rounds reported, and results not locked in memory are refused. The twenty-ninth covers the buffers kept between runs: a second step-1 run on kept buffers, whose gate counts from 1 again, still holds; buffers of another kind, or for another GPU, are replaced; and a release, or unloading the module, frees the buffers and drops the hold on the GPU. The thirtieth checks the flushes the doorbell round asks for, with and without `--no-barrier`. The thirty-first checks that each round records its channel, engine and queue slot, that a chosen channel is used, and that a channel the pool lacks is refused; the simulator has two channels in each pool. The thirty-second covers the Sentry's nonces: each record of a run on the test's own nonces checks from the record alone; rounds on the Sentry's nonces all check with the Sentry's key, the host decrypts none of their answers, and the CPU's and GPU's IVs stay in step; a table that starts two IVs late gives two flagged rounds on the test's own nonces and then the Sentry's; an entry whose counter matches but whose other IV bytes do not is not used; a table not locked in memory is refused before any IV is taken; nonces sealed with the wrong key stop the run, as on a GPU; and seven combinations of arguments are refused or run as before. The thirty-third covers a withheld key: probe rounds record the GPU's marker and the host's own seal of a test nonce, take no IV and decrypt nothing; a probe without the marker, or with the Sentry's nonces, is refused; and in strict mode, four rounds on the Sentry's nonces are followed by one with none, which is flagged, queues no decryption and ends the run, and strict without the Sentry's nonces is refused. The thirty-fourth covers live rounds, with a Sentry in a thread of its own at the other end of the mailbox: 8 strict rounds, each on the nonce the Sentry sealed for the IV the test posted, every answer back through the mailbox and checking, the test's stamps in order, the host decrypting nothing, the IVs in step; a Sentry silent for one round, which then runs on the test's own nonce, flagged, if not strict; a nonce sealed for another IV, not used; strict with a silent Sentry, which stops the channel and ends the run with the failure posted; and seven bad arguments refused, among them a mailbox not zeroed and one not locked in memory. Step 4's four: a GPU that behaves, with and without the marker and flushes, on the driver's channel and on a chosen one, nothing encrypted or decrypted; faults flagged (work that starts before the doorbell, a doorbell ignored, a launch that does not hold it, a damaged copy), and the GPU working afterwards; seven combinations refused, Confidential Computing mode first among them, before anything runs; and live rounds, the nonce in the clear, the IV the round's number, every answer the nonce, a silent Sentry's round run on the test's own nonce and flagged, a nonce for another IV not used, and early work flagged and posted. The simulated cipher is a toy, with four IV counters per channel as in the driver. It fails its tag check on a wrong IV, key or byte, as the real one does.
- **The new checks can fail.** In copies of the test, step 2 was broken five ways: the nonce encrypted with a fresh IV in place of the reserved one, the GPU's IV not noted, key rotation left on, a plain "parked" write in place of the encrypted one, and the "parked" encryption's IV not noted. Each made between one and fifteen checks fail. Step 3 was broken four ways: the CPU never ringing the doorbell, the test not naming its push to the hook, the nonce encrypted with a fresh IV, and the answer's IV not noted. Each made between four and fifteen checks fail. The one-call run was broken three ways: buffers set up again every 64 rounds, a failed copy of the results ignored, and Ctrl-C not checked. Each made one check fail, the one written for it. The kept buffers were broken four ways: not reset at the start of a run, the GPU not held, a release that forgets the buffers without freeing them, and buffers kept for another GPU used anyway. Each made between one and nine checks fail. `--no-barrier` keeping the decryption's flush made the check written for it fail. Rounds not recording their channel, and a chosen channel ignored, made three and two checks fail. The Sentry's nonces were broken nine ways: an entry matched by its counter alone, the host decrypting the answer to a Sentry's nonce, no flag for a round on the test's own nonce, an unreadable table not refused, no nonce of the test's own when the table has none, the answer recorded with the nonce's IV, a table accepted without the mode, the test's nonce left in the record of a Sentry round, and the table indexed one entry off. Each made between one and thirty-three checks fail. The probe and strict mode were broken four ways: the probe taking an IV, strict falling back to the test's own nonce, the probe recording the answer in place of the marker, and strict queuing the decryption anyway. Each made between one and four checks fail. Live rounds were broken five ways: the round posted under the wrong number, the nonce's IV not checked, a failed round not posted, the nonce's arrival not stamped, and strict falling back to the test's own nonce. Each made between one and six checks fail.
- **Step 4's checks can fail.** In copies of the test, step 4 was broken four ways: a live nonce never put in place, no check before the doorbell, the ready posted with the wrong IV, and the push not named to the hook. Each made between one and eleven checks fail.
- **Live rounds end to end, with no GPU.** `sim/run_live.sh`: see "Live rounds" above. Since step 4 it also runs `sim_live --plain` against `dblv_live --plain`: 200 rounds, every answer its nonce; and a plain Sentry against a host that expects keys gets no answer that checks. `sim/run_live_rdma.sh` does the same over software RDMA; it passed on the VM of December 12.
- **The Sentry's side.** `../sentry/dblv_nonce self-test` checks libspdm's AES-256-GCM against test case 14 of the GCM specification, then runs every command against a simulated driver and GPU: the channel found among 64, and not among too few or with another session's key; nonces sealed for the right IVs; answers that check, with an IV skipped; and a damaged answer, a nonce used twice, an answer that is not the nonce, a nonce changed on its way, and another session's key, each caught. In `../sentry/run_nv_tests.sh`, the key file the Sentry writes gives the first channel's keys that the mock GPU holds. The channel keys themselves were compared with NVIDIA's code by `../sentry/check_keys`.
- **A timing flaw, found and fixed.** The simulator showed a few rounds per run faster than the simulated GPU could be. Each poll read the clock before the memory, so an interrupt between the two stamped an event with an earlier time. It now reads the memory first. Ten runs since then were clean. The flaw was in step 1 too.
- **The runner.** It compiles with warnings as errors, and reports a bad UUID, a missing driver, and a missing device file correctly.
- **The kernel build.** With steps 1 to 3, the whole driver of release 620.85.02 compiles and links against Ubuntu's 6.8.0-138 kernel headers, with no warnings in the test or in the hooked driver file. `nvidia-uvm.ko` contains the test. This was done on a machine with no GPU, together with the relay of `../spdm-relay`. A machine with another kernel may still need fixes.
- **Releases 580.126.09 and 595.112.07 too.** The test, with the doorbell hook, also installs into both, and each driver compiles with it. With the Sentry's nonces, the whole driver of release 595.112.07 compiles with no warning in the test, and the installer's checks pass on all three releases. Release 595.112.07 is what Verda's confidential image had on December 11, 2026. It compiled there, on the VM, against its own kernel.
- **A first try on a GPU, on Verda, December 11, 2026.** An RTX PRO 6000 Blackwell Server Edition in Confidential Computing mode. The patched modules loaded, and the runner registered the GPU once it held the GPU's device file open, as the driver requires. `--stock` then ran the driver's own host test, whose plain semaphore write to host memory faulted (`FAULT_CC_VIOLATION`). The GPU needed a reboot, and the session ended there. Step 2 was then rewritten to signal only by encrypted writes, and the runner now refuses `--stock` and the plain modes in that mode.
- **A second try, the same day.** Step 2 rewritten to signal only by encrypted writes. The GPU's encrypted "parked" arrived in host memory 46 microseconds after the work was submitted. Then its wait on the gate word, a plain read of host memory, faulted (`FAULT_CC_VIOLATION`, `ACCESS_TYPE_VIRT_READ`), as scenario 16 of the simulator foresaw. The GPU needed a reboot. So in that mode the GPU may neither read nor write host memory in the clear.
- **A third try, the same day: step 3 works.** The patched driver was built on the VM in 35 seconds and loaded as the first driver after a start. A channel whose queue entry is written, but whose doorbell is not rung, waits for the doorbell, as NVIDIA's work launch channel does. 306,052 rounds ran on both kinds of channel with no fault and no flag. The results are under "Step 3 on a GPU" above, and the raw times in the archive's `2026-12-11-c/`.
- **A fourth try, December 11, later the same night: on Sentry-keyed channels.** After a Sentry ran the GPU's session through the relay, 411,516 rounds with no fault and no flag, including `--no-barrier`, kept buffers, and rounds 1 second apart. The results are under "The fourth check" above, the raw times in the archive's `2026-12-11-d/m/`.
- **A fifth try, December 12: the clocks.** The cause of the fast first rounds, and of the gap penalty, was the GPU idling down. With the clocks locked, 2.56 microseconds at the fastest. See "The fifth check" above.
- **Not checked: whether anything else rings the same channel.** Other work on the same channel during a round would ring its doorbell, and start the round early. It would be flagged `0x1`. None of over a million rounds was, but nothing else was using the GPU. In use, the round needs a channel of its own, which also lets the Sentry keep count of the channel's IVs.
- **Not checked: Hopper, and the B200.** Only one GPU, the GB202, has run step 3.
- **A sixth try, December 12: the Sentry's nonces.** The Sentry found the channel's keys from the test's records, and the GPU opened 200,001 of the Sentry's nonces, all answers checking. The IV format, the zero mask and the IV rotation behaved as the driver's source says. See "The sixth check" above.
- **A seventh try, December 12: the key withheld from the host.** The GPU started with the host holding every key but channel 8's host-to-GPU key; the probe confirmed the channel and the host's lack of the key; 200,001 rounds on the Sentry's nonces checked. See "The seventh check" above.
- **An eighth try, December 12: live rounds, stage 2.** The Sentry, a separate process on the GPU's VM, timed 122,000 rounds over UDP loopback with the key withheld; all checked. See "Live rounds" above.
- **A ninth try, December 12: live rounds over RDMA.** 102,000 rounds over software RDMA with the key withheld, all checked. The VM's ConnectX card could not write the confidential guest's memory. See "Over RDMA" above.
- **Two CPU VMs, December 12: live rounds across Verda's network.** The simulated GPU on one, the Sentry on the other, over their ConnectX functions: 395,000 rounds, all checked. 10.0 µs at the fastest for the network and both cards, as NVIDIA's own test; 6–7 µs more after an idle gap, which two warm-up reads straight before the nonce remove. The path cools within 10–50 µs. In bursts of 1,010 rounds, rounds 11 on gave a 5% point of 10.12–10.25 µs every time, and 200 bursts over 14 minutes stayed within 10.14–10.36. Bulk traffic of up to 44 Gb/s alongside added at most 0.3 µs. The cards' own time stamps put 9.2–9.3 µs of the 10.0 card to card. Over UDP through the kernel, the same path took 20.0 µs at the fastest and 28.1 at the median. RDMA writes, sends and reads cost the same within 0.3 µs; a single read, 9.46 µs, times the path with no host CPU. The cards' port stamps gave the wire alone, 7.3–7.5 µs, and removed the Sentry's own 5.6 µs over UDP. See "Between two machines" above.
- **A tenth try, December 12: the real GPU from another machine.** The Sentry on a CPU VM; the host in its confidential VM, channel 8's key withheld, the mailbox in shared pages (`shmem/`); the Sentry pulling the answers by RDMA reads. 210,400 rounds over RDMA and UDP, all checked. 16.77 µs at the fastest from the other CPU VM (100 µs gap, 2 warm-up reads), 16.88 from the first. See "The real GPU from another machine" above.

## Known limits

- **The test keeps its buffers from one run to the next.** With them it holds the GPU, as a registered process does. Without that hold, the driver tears down its GPU state, channels included, when the last runner exits, and sets it all up again for the next. Each run resets the buffers' contents first. `dblv_gate --release` frees the buffers and drops the hold, and so does unloading `nvidia-uvm`, through a call that `apply_to_driver.py` adds to the module's exit. While the hold lasts, the driver keeps its state for that GPU even with no process using it. In the fourth try single-round runs 5 seconds apart then took about 9.9 microseconds, as fast as the rest, against about 17 without.
- **A run is one call.** The test sets up its buffers once, runs every round, and writes each round's result straight into the runner's memory, 48 bytes a round, at most 10,000,000 rounds. The test holds the driver's lock while it writes, so it must not wait for a page. The runner therefore locks the results in memory first, which needs root, and the test uses a copy that fails rather than wait. Ctrl-C ends a run between rounds; the rounds already done are reported.
- **A stuck round cannot be interrupted.** If the GPU stops responding, the test waits in the kernel for the driver to report an error. If the driver never does, reboot.
- **A long park may end in a GPU error.** That is the point of the 10-minute test. Afterwards the driver may refuse all work until the modules are reloaded.
- **Step 1 says nothing about Confidential Computing.** Its modes refuse to run there. On Google Cloud, run step 1 on an ordinary VM and step 2 on a Confidential VM.
- **Step 4 times the path, and proves nothing else.** With no keys, the host could answer for the GPU, and nothing stops a Sentry's nonce being read on the way. Its live rounds have run over the cards' RDMA with the GPU simulated, between two ordinary VMs, but not yet with the real GPU.
- **In Confidential Computing mode, load the patched modules first.** After an unload, the GPU refuses every driver until the VM restarts, even the stock one. Hold the stock driver back with `../spdm-relay/hold-stock-driver.conf`, restart, and load ours as the first driver.
- **A fault there needs a reboot.** A plain read or write of host memory leaves the GPU unusable until the VM restarts. On Verda the shutdown that followed took five minutes, and a Force shutdown.
- **A failed decryption stops the channel.** If the tag check fails on the GPU, the driver reports a channel error and the run ends. That should happen only if the gate did not hold, or the IVs fell out of step.
- **The first round after set-up is slow.** In the third try it took 3 to 8 microseconds longer. With buffers now kept between runs, it applies to the first run only. Leave that round out of a bound.
- **At idle clocks, everything is slower.** Lock the GPU's clocks before measuring. Unlocked, the GPU idles down about 11 seconds after it starts, rounds take about three times as long, and rounds far apart lose the fastest times.
- **With the driver's built-in tests on, IVs rotate every 500 or so messages** unless the module is loaded as `load.sh --gate-test` loads it. A rotation does not break a round: rounds whose IV has no nonce in the table use the test's own, flagged `0x40`.
- **With a table, the clock is the host's.** The Sentry's nonces are handed over before the run, so the host could start rounds early; the times are the host's, from its doorbell. Live rounds put the clock with the Sentry. They have run on a GPU with the Sentry on the same VM, over UDP and over software RDMA; and across Verda's network over the cards' RDMA, with the GPU simulated. And with the real GPU across Verda's network, the Sentry pulling the answer from shared pages (`shmem/`) by RDMA reads.
- **Times on other GPUs do not carry over to Blackwell.** The method does. The numbers need repeating on the target.
