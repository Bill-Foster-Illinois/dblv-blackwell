# Renting on Verda

How we rented the machines, on [Verda](https://verda.com) (formerly DataCrunch, based in Finland). There is no quota to request: you add funds and start a machine. Written from December 2026. Prices and the console's labels change, so check them when you start.

## What to rent

| | GPU VM (stages 3 and 4) | CPU VMs (stages 2 and 4) |
|---|---|---|
| Kind | Confidential computing | Ordinary |
| Instance type | 1x RTX PRO 6000 CC 96GB, on demand | The smallest CPU instance: 4 vCPUs, 16 GB |
| Image | Ubuntu 24.04 + CUDA 13.4 Open + CC | Ubuntu 24.04 |
| GPU | RTX PRO 6000 Blackwell Server Edition (GB202), already in confidential mode | none |
| Confidential technology | AMD SEV-SNP | none |
| Network | An SR-IOV function of a ConnectX-6 Dx, 100 Gbit/s, RoCE | The same |
| Price, December 2026 | $3.29 an hour with its 50 GB disk | $0.062 an hour with disk |

- **An ordinary GPU VM, for timing without confidential computing:** "1x RTX PRO 6000" (`1RTXPRO6000.30V`), image "Ubuntu 24.04 + CUDA 13.4 Open", $3.32 an hour with its disk on December 20. It had driver 580.196.07 and a ConnectX function, whose RDMA driver needs `linux-modules-extra`. Its timings prove nothing about the GPU's identity (step 4 of `semaphore-gate/`).
- **Use on demand, not spot.** A spot VM can be taken back at any moment.
- **Put all of them in one location** (we used FIN-03), so they share a private network.
- **Larger confidential GPUs.** Verda also lists B200 CC and B300 CC, as 4 or 8 GPUs only, at about $14 a GPU-hour. Its documents don't say whether a confidential VM gets an RDMA card on InfiniBand; ask them before booking.

## Set up once

1. **Make an account** at the console, and confirm your e-mail address.
2. **Add funds.** Verda takes payment in advance. $25 covers this whole guide.
3. **Add your SSH key:** Keys, SSH Keys, Create. Paste the public half of a key you made for these tests (`ssh-keygen -t ed25519 -f ~/.ssh/dblv`), and set `SSH_KEY="$HOME/.ssh/dblv"` in `scripts/config.sh`. Choose it each time you start a VM: a key added later doesn't reach a running VM.

## Start a VM

Choose the instance type, location, image, SSH key, and the default 50 GB disk; about 30 GB stays free after the build. The charge starts when the VM starts. The console shows its public address (for SSH) and its private address (for the rounds). Log in as root: `ssh -i ~/.ssh/dblv root@ADDRESS`.

## Things that differ from other clouds

- **A shut-down VM is still billed.** Only deleting it stops the charges.
- **A confidential VM can't restart itself.** A reboot from inside doesn't come back. Restart from the console: **Shutdown**, then **Start**. It takes about 5 minutes.
- **The console signs you out after a while.** Sign in again before you need it.
- **NVIDIA's driver is already installed** on the confidential image. Our scripts build the same release of the open driver, patched, and hold NVIDIA's own back.
- **Unsigned modules load.** The confidential image had no Secure Boot and no kernel lockdown.
- **The minimal CPU image lacks the RDMA driver.** `scripts/cpu-vms/setup-vm.sh` installs it (`linux-modules-extra`, then `modprobe mlx5_ib`).

## Stop paying

1. In the console, open each instance and choose **Delete**.
2. **Tick its disk for deletion too.** Verda keeps every disk not ticked, and bills it.
3. Deleted disks wait in a trash for 96 hours. To delete them at once: **Block volumes**, open **Deleted storage**, **Empty trash**, and type `delete all`. This can't be undone.
4. Check that Instances and Block volumes are both empty, and that the balance has stopped falling.

## If something goes wrong

- **The GPU is stuck** ("Xid 154" or "requiring os reboot" in the kernel log): restart from the console. The shutdown may hang; after five minutes use **Force shutdown**.
- **The VM stops answering:** Shutdown, wait until it shows offline, then Start.
- **No capacity** for the instance type: try another location, or later. On December 12 the RTX PRO 6000 CC was unavailable for several hours.
- **You can't connect:** check that your key was chosen when the VM was started.

## What it cost us

The GPU sessions in December cost $0.70 to $2.10 each when scripted ahead, and about $14 for one long session with idle waits. The two CPU VMs cost about $0.06 an hour each.
