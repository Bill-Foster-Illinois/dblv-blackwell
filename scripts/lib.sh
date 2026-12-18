# Shared by the scripts that run from your own machine.
top="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
config="$top/scripts/config.sh"
[ -r "$config" ] || { echo "error: copy scripts/config.example.sh to scripts/config.sh and fill it in" >&2; exit 1; }
# shellcheck source=/dev/null
. "$config"
ssh_to() { local where=$1; shift; ssh -o StrictHostKeyChecking=accept-new -i "$SSH_KEY" "$SSH_USER@$where" "$@"; }
copy_to() { local where=$1; shift; local dest=$1; shift; scp -q -o StrictHostKeyChecking=accept-new -i "$SSH_KEY" "$@" "$SSH_USER@$where:$dest"; }
copy_from() { local where=$1; shift; scp -q -o StrictHostKeyChecking=accept-new -i "$SSH_KEY" "$SSH_USER@$where:$1" "$2"; }
stamp="$(date +%Y%m%d-%H%M%S)"
