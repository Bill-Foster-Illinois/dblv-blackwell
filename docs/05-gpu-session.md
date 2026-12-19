# Stage 3. The GPU: three restarts

One confidential GPU VM, three sessions. Each session needs a fresh start of the VM, because in confidential-computing mode the GPU accepts only the first driver after a start. Read the [lessons learned](08-lessons-learned.md) first: most of them bite here.

**Cost:** about $3.30 an hour; two to three hours with the restarts, about $10. **Records:** the figures below are from Verda, December 11 and 12, 2026: an RTX PRO 6000 Blackwell Server Edition (GB202) in an AMD SEV-SNP VM, NVIDIA driver 595.112.07, Ubuntu 24.04.

**Ours** comes from separate sessions on December 11 and 12, not from one run of these scripts. In the [release archive](https://github.com/Bill-Foster-Illinois/dblv-blackwell/releases/tag/v1.0): 3.3 in `2026-12-11-d`, 3.4 in `2026-12-12-a`, 3.5 in `2026-12-12-b`, 3.6 and 3.7 in `2026-12-12-c`, 3.8 in `2026-12-12-d`, and stage 4 in `2026-12-12-f`. The capture of 3.2 is left out, as it holds the GPU's certificates. So, with the clocks locked, the GPU's floor was 2.27 µs in one session, and 2.54–2.57 µs in the others.

The session scripts are cleaned-up versions of the ones we ran. They were checked for syntax, but not rerun on rented machines.

```mermaid
flowchart LR
    P[3.1 Prepare<br/>build, hold driver] -->|restart 1| C[3.2 Capture<br/>certificates check]
    C -->|restart 2| R[3.3-3.5 Relay, floor,<br/>Sentry's nonces]
    R -->|restart 3| W[3.6-3.8 Key withheld,<br/>probe, strict, live]
    W --> S[Stage 4<br/>same session]
```

## 3.1 Prepare

1. Rent the GPU VM, in the same location as your CPU VMs from stage 2 if you'll do stage 4. On Verda: "1x RTX PRO 6000 CC", on demand, image "Ubuntu 24.04 + CUDA 13.4 Open + CC". See [renting on Verda](renting-on-verda.md).
2. Put the repository on it, at `/root/dblv-blackwell`, and build:

   ```bash
   git clone https://github.com/Bill-Foster-Illinois/dblv-blackwell.git /root/dblv-blackwell
   /root/dblv-blackwell/scripts/gpu/prepare-vm.sh
   ```

   It reads the release of NVIDIA's installed driver, fetches the same release of the open driver, applies the relay and the gate test, and builds it (35–40 seconds on the VM). It builds the Sentry, the runners and the shared-pages module. Last, it holds NVIDIA's own driver back from loading at the next start.
3. **Restart the VM from the provider's console:** on Verda, **Shutdown**, then **Start**. A reboot from inside a confidential VM doesn't come back.

## 3.2 Restart 1: capture

```bash
/root/dblv-blackwell/scripts/gpu/session1-capture.sh
```

The patched driver runs the GPU's SPDM session itself, as the stock driver would, but logs every frame. The Sentry then checks the GPU's certificate chain against the chip's profile, offline.

**Pass:** `nvidia-smi` shows the GPU, and `check_capture` accepts the capture. *Ours:* the GB202's chain, 1,598 bytes, checked against the GB202 profile; the session took 6 frames each way.

Restart from the console.

## 3.3 to 3.5 Restart 2: the Sentry runs the session

```bash
/root/dblv-blackwell/scripts/gpu/session2-relay-and-floor.sh
```

| Step | What happens | Pass | Ours |
|---|---|---|---|
| 3.3 | The relay program and a watcher start first, then the driver loads. The Sentry runs the session through the relay and hands the host the whole key (test-only) | `nvidia-smi` shows the GPU | 7 frames each way, 0.15 s |
| 3.4 | Doorbell rounds, with the clocks locked: the GPU's floor | No flag, no fault | **2.56 µs** fastest, 5% 2.68 (without the optional flushes) |
| 3.5 | `dblv_nonce find` locates the test's channel in the seed chain; `prepare` seals 250,000 nonces; the GPU runs on them; `check` opens every answer | Every answer checks | Channel 8; 200,001 rounds, all checked |

With the clocks left alone, the same rounds take 7.00 µs: the GPU drops to its idle clocks 11 seconds after it starts.

Restart from the console.

## 3.6 to 3.8 Restart 3: every key but one

```bash
/root/dblv-blackwell/scripts/gpu/session3-withheld-key.sh
```

| Step | What happens | Pass | Ours |
|---|---|---|---|
| 3.6 | The Sentry withholds channel 8's host-to-GPU key. The driver logs which channel got the filler. A probe round checks that the rounds run on channel 8, and that the host holds only the filler | `dblv_nonce probe`: PASS | Passed; the channel was 8 in every session |
| 3.7 | Strict rounds: the runner refuses any round without a Sentry's nonce | Every answer checks | 200,001 rounds, all checked; **2.27 µs** fastest on that VM, 5% 2.41 |
| 3.8 | Live rounds: the Sentry, a separate process on the same VM, seals each nonce for the IV the host posts, sends it over UDP, and times the answer | Every answer checks | **4.84 µs** fastest, 5% 5.15, median 6.02 |
| 4.1 | Load the shared-pages module, for stage 4 | `dblv_shmem: ready; memory encryption is on` | Loaded |

Leave the VM running and go straight on to [stage 4](06-gpu-from-another-machine.md). It uses this session's keys.

## Where the 4.84 µs goes

| Part | Fastest |
|---|---|
| The GPU: doorbell to sealed answer | 2.56 µs |
| The host: nonce handed to the test, doorbell, answer handed out | 0.29 µs |
| The kernel's UDP loopback and socket calls, both ends busy-polling | 1.69 µs |

## If something goes wrong

- **No key file; the session failed.** Check `sentry.log` and `load.log` in the session's folder. The usual causes: the Sentry started too late (the GPU gives up after 3–5 seconds), or it asked for measurements the GPU's boot firmware never answers. Restart and try again.
- **The probe fails, or names another channel.** Set `CHANNEL` to the one it names, restart, and run session 3 again.
- **A round is flagged, or "Xid" appears in the kernel log.** In strict mode a missing nonce stops the channel. Restart.

More detail: [`spdm-relay/README.md`](../spdm-relay/README.md) and [`semaphore-gate/README.md`](../semaphore-gate/README.md), "Step 3 on a GPU".
