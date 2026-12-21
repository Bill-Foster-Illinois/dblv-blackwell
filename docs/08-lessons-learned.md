# Lessons learned

Each of these cost a restart, an hour, or an afternoon. They are listed roughly in the order you'd meet them.

## Renting

- **A shut-down VM is still billed.** Only deleting the VM stops the charge, and its disk is billed separately until you tick it for deletion too. On Verda, deleted disks then sit in a trash for 96 hours unless you empty it.
- **A confidential VM can't restart itself.** A reboot from inside doesn't come back. Restart from the provider's console: Shutdown, then Start. Plan each GPU session around one restart.
- **The console signs you out after a while.** Sign in again before you need a restart in a hurry.
- **The installed driver isn't the one the documents name.** Verda's documents named 580.126.09; the image had 595.112.07. Build against whatever `modinfo -F version nvidia` says, as `prepare-vm.sh` does.
- **Device names can change across a restart.** The GPU VM's RDMA device was `mlx5_0` before a restart and `rocep3s0` after. Look it up each time (`rdma link show`).
- **Cheap CPU VMs are a good rehearsal.** They had the same network card as the GPU VM, at 2% of the price.
- **An ordinary GPU VM has the card, but not its RDMA driver.** Verda's non-confidential RTX PRO 6000 VM (driver 580.196.07 on December 20) had a ConnectX function on `eth0`; `linux-modules-extra` and `modprobe mlx5_ib` made it an RDMA device.

## Starting the GPU

- **Ours must be the first driver after a start.** In confidential mode, once any driver has let go of the GPU, the GPU refuses every driver, NVIDIA's own included, until the VM restarts. Hold NVIDIA's driver back before the restart (`spdm-relay/hold-stock-driver.conf`, and disable `nvidia-persistenced`).
- **Start the relay and the Sentry before the driver.** On Verda's image the GPU starts the moment the driver loads, and its firmware gives up if the session's first frame comes 3 to 5 seconds late. A watcher that starts the Sentry as soon as the relay device appears is reliable.
- **Don't ask the GPU's boot firmware for measurements.** It never answers, and the driver gives up after 60 seconds. NVIDIA's own driver asks for neither measurements nor a heartbeat at boot (`--no-measurements --no-heartbeat`).
- **The GPU may not write host memory in the clear in confidential mode.** One plain semaphore write stopped the GPU with `FAULT_CC_VIOLATION`, and needed a restart. So did a GPU wait on a word of host memory. Everything between the GPU and the host goes through the copy engine, encrypted. That is why the round uses a held-back doorbell, not a gate in host memory.

## Timing the GPU

- **Lock the GPU's clocks, with persistence mode on.** Without `nvidia-smi -pm 1`, on an ordinary VM, the lock was lost as soon as `nvidia-smi` exited, and the runs went at idle clocks. Check the clocks after a run, not only before.
- **Lock the GPU's clocks.** About 11 seconds after it starts, the GPU drops to its idle clocks (180 MHz), and these small rounds never wake it: 7.0 µs a round instead of 2.6. The first rounds after a restart looked fast only because the clocks hadn't dropped yet.
- **The driver's built-in tests change the key rotation.** With `nvidia-uvm`'s tests switched on, a channel's IVs rotate every 498 messages, which left the Sentry's table of sealed nonces behind. `load.sh --gate-test` restores the usual limit.
- **Strict mode works, and it is unforgiving.** If a nonce never arrives, the round rings the doorbell on nothing the GPU can open, the channel stops (Xid 71), and the GPU needs a restart. Run anything risky (a new transport, a first try over a card) after the safe tests.
- **Check the channel before sending anything.** The withheld channel was place 8 in the seed chain in every session we ran, but the probe is what proves it.

## The network

- **A network card can't write a confidential VM's memory.** Under AMD SEV-SNP all device DMA goes through bounce buffers, so ordinary RDMA appears to connect and then nothing arrives. NVIDIA's own `ib_write_lat` hangs the same way. Shared pages fix it for the mailbox.
- **Nor can it write the RDMA library's queues.** The completion queue lives in the program's private memory, so the card's reports of finished work never arrive. Sends still work for a while (the card fetches small work through its doorbell page), which is why our first try ran 96 rounds before stopping. The fix is a host that sends nothing: pull mode.
- **Reads can be torn.** A 104-byte RDMA read spans two cache lines, and the card may read them at different moments. Up to 156 reads in 20,000 rounds showed a round's number with the previous round's answer (from the summaries of stage 2 runs, whose records were deleted with the VMs). Accept an answer only when it opens to the nonce, never on the round number alone. This also keeps the clock honest.
- **An idle path is slow.** After 50 µs of quiet, Verda's path took 6–7 µs longer. Two RDMA reads just before the nonce fix it, for 5–10 µs. Or time a burst and take a low percentile.
- **A far card's acknowledgements are delayed.** Its RDMA acknowledgement of a write can come long after the write landed, so the acknowledgement times nothing useful. They are also the far side's, so they prove nothing.
- **Reading a card's clock is slow in a VM.** Each reading took 1.4 µs, a system call in these VMs, so mapping card times onto the CPU's clock is uncertain by ±0.7 µs.
- **Port stamps are exact, but only for UDP.** The cards stamp packets at the port in hardware, which removes the Sentry's own software from a UDP round trip exactly. RDMA's reliable writes can't be port-stamped.
- **Placement matters more than anything in software.** The GPU VM was 4 µs of wire farther from the CPU VMs than they were from each other. Two ordinary GPU VMs, on December 20, were farther apart still: 13.56 µs for an echoed RDMA write, against 9.78 µs between the CPU VMs. Two connections, faster polling and card stamps together changed nothing measurable.

## Process

- **Write each session as a script before the VM starts.** A restart costs about 5 minutes and money; a typo in an interactive session costs a restart.
- **Copy the records off before you delete anything.**
- **Stop only the processes you started, by their process ID.** A broad `pkill -f` pattern once matched the remote shell running the session.
- **Test on a simulator first.** The GPU simulator caught most logic errors before any rented hour was spent. The faults it couldn't catch were all about the confidential VM: memory encryption and the GPU's refusals.
