# Copy to scripts/config.sh and fill in. The scripts that run from your own
# machine read it. scripts/config.sh is ignored by git: keep addresses out of
# the repository.

SSH_KEY="$HOME/.ssh/id_ed25519"   # the key you gave the cloud for these VMs
SSH_USER=root

# Stage 2: two CPU VMs. Stage 4: HOST_VM is the GPU VM.
HOST_VM=203.0.113.10            # public address of the host-side VM, for ssh
HOST_PRIVATE=10.0.0.1           # its address on the private network, for the rounds
SENTRY_VM=203.0.113.11          # public address of the Sentry's VM, for ssh

NETDEV=eth0                     # the network interface with the RDMA card, on both VMs

# Where results are copied back to, on your machine.
RESULTS="$HOME/dblv-results"
