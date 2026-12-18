# What you need

## For stages 0 and 1 (no GPU, free)

- **A Linux machine with Ubuntu 24.04.** Windows works too, through WSL's Ubuntu. A laptop is enough.
- **About 10 GB of disk** for the build folder (`~/dblv-build`) and the driver sources.
- **Internet access** while building. The scripts fetch NVIDIA's open driver, DMTF's libspdm and spdm-emu from GitHub, and, if your system lacks it, CMake from PyPI.
- **sudo once,** to install packages with `scripts/setup-ubuntu.sh`. Everything else runs as an ordinary user.

## For stages 2 to 4 (rented machines)

| Machine | What we used | Price, December 2026 | Used in |
|---|---|---|---|
| Two small CPU VMs | Verda's smallest CPU instance: 4 vCPUs of an AMD EPYC Turin, 16 GB, with an SR-IOV function of a ConnectX-6 Dx at 100 Gbit/s | $0.062 an hour each, with disk | Stages 2 and 4 |
| One confidential GPU VM | Verda's "1x RTX PRO 6000 CC": an RTX PRO 6000 Blackwell Server Edition (GB202) in confidential-computing mode, in an AMD SEV-SNP VM, with a ConnectX-6 Dx function | $3.29 an hour, with disk | Stages 3 and 4 |

All three must be in the same location, on the same private network. We used Verda's FIN-03. See [renting on Verda](renting-on-verda.md) for the steps, prices and pitfalls.

**Budget.** Stage 2 takes one to two hours of the CPU VMs: about $0.25. Stages 3 and 4 take two to three hours of the GPU VM with three restarts: about $10. Allow $25 of credit, since Verda takes payment in advance.

**Other providers.** Any cloud that offers a Hopper or Blackwell GPU in confidential-computing mode, in a VM whose kernel modules you can load, should work for stage 3. For stage 4 you also need an RDMA-capable network card in each VM, on one private network. We have only run on Verda.

## Things you must be able to do on the GPU VM

- **Load your own kernel modules.** Verda's image had no Secure Boot and no kernel lockdown, so unsigned modules load.
- **Restart the VM from the provider's console.** A confidential VM can't restart itself (see [lessons learned](08-lessons-learned.md)).
- **Log in as root,** or use sudo.

## Knowledge that helps

None of this is required, but each makes the guide easier: C and shell scripting, building a Linux kernel module, the basics of RDMA, and a passing acquaintance with NVIDIA's confidential-computing mode. [How it works](how-it-works.md) covers the ideas.
