# The guide

Read in this order. Stages 0 and 1 need no GPU.

1. [How it works](how-it-works.md): the ideas, in one page
2. [What you need](01-what-you-need.md)
3. [Stage 0. Build](02-build.md)
4. [Stage 1. No GPU: the logic](03-no-gpu.md)
5. [Stage 2. Two CPU VMs: the network alone](04-network-two-cpu-vms.md)
6. [Stage 3. The GPU: three restarts](05-gpu-session.md)
7. [Stage 4. The real GPU from another machine](06-gpu-from-another-machine.md)
8. [Results](07-results.md)
9. [Lessons learned](08-lessons-learned.md)

Also:

- [Renting on Verda](renting-on-verda.md): accounts, prices, restarts, and how to stop paying
- [The network design note](network-design.md): what a round trip under 10 µs needs, and a design for the network path
- The component READMEs, with every check and measurement in full: [`sentry/`](../sentry/README.md), [`spdm-relay/`](../spdm-relay/README.md), [`semaphore-gate/`](../semaphore-gate/README.md)
