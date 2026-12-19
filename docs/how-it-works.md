# How it works

A short tour of the ideas, for readers new to confidential computing or to timing round trips. Each section points to the folder that has the detail.

## The goal: a round trip that only the GPU can complete

The Sentry, a small trusted machine, wants an upper bound on how far away a GPU is. It sends a fresh random secret, the nonce, and times how long the GPU takes to send it back. Nothing travels faster than light in a vacuum, about 300 metres a microsecond, and the signal goes there and back, so each microsecond of round trip allows at most about 150 metres of distance. Light in fiber is slower, about 200 metres a microsecond, so over fiber the GPU must be nearer still; the bound uses the vacuum speed because a cheater could relay by radio.

The bound means something only if nothing nearer than the GPU can answer for it. The machine around the GPU, the host, is not trusted. So the answer must need something only the GPU has.

## Confidential computing gives the GPU keys of its own

In NVIDIA's confidential-computing mode (Hopper and Blackwell), the GPU and the driver run an **SPDM session** when the GPU starts. SPDM is DMTF's standard for a host to check a device's identity and agree keys with it. From the session's secret, the export master key, both sides derive the same keys:

- **Keys named by a label**, for the GPU's own processors (the GSP and SEC2), among them a heartbeat key the driver uses to check the GPU is alive.
- **A key pair for each copy-engine channel**, from a seed chain: a host-to-GPU key for what the host sends, and a GPU-to-host key for what the GPU sends back. A channel's place in the chain is the number of copy-engine channels keyed before it.

Everything the GPU and host exchange through a copy engine is sealed with AES-256-GCM under these keys. The GPU checks each seal, and refuses what fails.

## The Sentry runs the session, and keeps one key

Normally the driver runs the SPDM session, and so holds every key. Here, a patch to NVIDIA's open driver lets the Sentry run it instead, through a relay ([`spdm-relay/`](../spdm-relay)):

```
Sentry  --TCP-->  spdm_relayd  --/dev/nvidia-spdm-relay-->  patched driver  -->  GPU
```

The frames after the first few are encrypted with keys only the Sentry and the GPU hold, so the relay learns nothing from them. At the end, the Sentry hands the host a **key package**: every key the host needs to run the GPU, except **one channel's host-to-GPU key**. The host can then run the GPU normally, but it can neither open a nonce sealed under that key, nor seal one the GPU would accept.

## The round

The round runs on that one channel ([`semaphore-gate/`](../semaphore-gate)):

1. The host queues a round on the GPU with its doorbell held back: a copy-engine decryption of the nonce into protected GPU memory, then an encryption of it back to host memory. It tells the Sentry which IV the GPU will use.
2. The Sentry seals a fresh nonce for that IV, with the key it kept, and sends it. **Its clock starts.**
3. The host puts the sealed nonce where the GPU will read it, and rings the doorbell.
4. The GPU decrypts the nonce, checking its seal, and encrypts it back out under the channel's GPU-to-host key.
5. The answer goes back to the Sentry, which opens it. **Its clock stops** when the answer opens to its nonce.

The Sentry refuses to seal for an IV that is not after the last one, since two nonces under one key and IV would give away their difference.

## Proving which channel and which key: the probe

Before any nonce is sent, a probe round has the GPU encrypt a marker under the channel's GPU-to-host key, and the host seal a test nonce with its own key for the channel, which never goes to the GPU. The Sentry checks both: the marker opens with channel 8's key, so the round runs on channel 8; and the host's test nonce does not open with the withheld key, so the host doesn't hold it. Only then does it send real nonces.

## Getting the nonce there fast

The first measurements ran the Sentry on the same machine, over UDP through the kernel: 4.84 µs at the fastest. Across a network, the kernel's network stack is too slow, so the rounds go by **RDMA**: the network card writes straight into the other machine's memory, with no kernel and no copy.

In a confidential VM, though, a network card can't write the VM's encrypted memory. Its writes land in bounce buffers. Two pieces fix that:

- **Shared pages** ([`semaphore-gate/shmem/`](../semaphore-gate/shmem)): a small kernel module that gives a program pages the VM has shared with devices, as a dma-buf the card can register. The mailbox holds only sealed nonces and sealed answers, so sharing it gives nothing away.
- **Pull mode**: the card still can't write the RDMA library's own queues, which live in the program's private memory. So the host sends nothing at all. The Sentry writes the nonce, then polls the mailbox for the answer with a stream of RDMA reads, which the host's card answers by itself.

## What the round trip proves

The Sentry's clock bounds the distance only if every delay counted is real travel or real work. Two rules keep it honest:

- **Only delays on the Sentry's side may be subtracted**, such as its own software or card, once measured.
- **On the host's side, nothing may be subtracted** except the GPU's own floor, once proven. A host could hide distance in any other delay it claims.

So far: 16.8 µs from another machine, about 2.5 km, or 2.15 km after subtracting the GPU's 2.56 µs. See [the results](07-results.md).
