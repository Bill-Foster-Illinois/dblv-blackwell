# The SPDM relay

When NVIDIA's driver starts a GPU in confidential-computing mode, it runs an SPDM session with the GPU. The driver ends up holding the session's secret, and every key the GPU uses comes from that secret.

For a Sentry to hold the secret instead, the Sentry must run the session. Its messages can reach the GPU only through the host. This folder is that path: a patch to NVIDIA's open driver, and a small program.

```
Sentry  --TCP, this machine only-->  spdm_relayd  --/dev/nvidia-spdm-relay-->  patched driver  --shared buffer-->  GPU
```

The Sentry is in `../sentry`. The relay has run on a real GPU, first with the whole key handed over and then with every key but one: see "What has been checked".

## What happens when the driver starts a GPU

1. **The GPU waits.** Its boot firmware starts an SPDM responder and waits for the host.
2. **The driver waits too.** The stock driver would now run the session. Started with `RmSpdmRelay=1`, the patched driver creates `/dev/nvidia-spdm-relay` and waits for a Sentry, for up to 300 seconds.
3. **Frames pass through.** The relay program hands the driver each frame the Sentry sends. The driver checks the frame's 12-byte header and passes it to the GPU with the same function the stock driver uses. The GPU's answer goes back the same way.
4. **The Sentry says its last word.** A key for the host; or, on Blackwell, a key package with every key the host needs but one; or that the host gets none.
5. **The driver goes on, or gives up.** With a key, it derives its own keys from it as the stock driver does, signals the GPU, and the GPU boots. With a key package, it takes its keys from the package instead (below). With none, starting the GPU fails.
6. **The device goes away.** The relay is over.

Without `RmSpdmRelay=1` the patched driver behaves as the stock driver does.

## What the host learns

- **Handed the key, the host learns everything.** The export master key is the one every other key comes from. The Sentry holds the secret, but so does the host.
- **Handed a key package, it learns every key but one.** See "Every key but one", next.
- **The path itself gives the host nothing.** The first few messages are plain SPDM and carry no secret. Every later frame is encrypted with keys that only the Sentry and the GPU hold.
- **The patch enforces nothing.** A host can load the stock driver and run the session itself. What stops that must come from elsewhere.
- **The driver needs some keys to work at all.** On Blackwell, from release 620, they include the heartbeat key, with which the driver checks the GPU's heartbeat; it halts the GPU when the check fails. The key package gives them all.

## Every key but one

On Blackwell, the host's driver derives two kinds of keys from the export master key, and the GPU's firmware derives the same ones itself. The host's copies are used only on the CPU's side.

- **Keys named by a label.** 13 in release 595, 14 in 620: the GSP's and SEC2's, the heartbeat key among them.
- **One key pair for each copy-engine channel,** from a seed chain. Each new channel takes a host-to-GPU key and a GPU-to-host key from the current seed, and the seed moves on. A channel's place in the chain is the number of copy-engine channels keyed before it.

With `sentry_nv_test --withhold-channel W`, the Sentry's last word is a key package (`../sentry/nv_key_package.h`, 3,152 bytes) in place of the export master key. It holds the labelled keys, the key pairs of channels 0 to W − 1, channel W's GPU-to-host key, and the seed for channel W + 1. It does not hold channel W's host-to-GPU key, nor any seed it follows from.

- **Why that key.** Without it, the host cannot open a nonce the Sentry seals for channel W, so it cannot answer one without the GPU. A host that cannot answer without the GPU cannot pretend its GPU is nearer than it is.
- **Why the host keeps the other key of channel W.** The driver reads its own progress reports on the channel with it. They come from the GPU, encrypted with that key.
- **What the driver does with the package.** The installer adds three hooks to NVIDIA's keystore, each a few lines: a labelled key comes from the package in place of the export master key (`confComputeKeyStoreDeriveKey_GH100`, which Blackwell uses for these keys); there is no first seed to derive (`confComputeDeriveInitialKeySeed_GB100`); and the first W + 1 copy-engine channels take their keys from the package, after which the driver goes on from the seed it was given (`confComputeKeyStoreDeriveViaChannel_GB100`). In place of channel W's host-to-GPU key the driver gets a filler, `DBLV withheld; not the real key!`. The driver's log names the channel that got it.
- **What follows for channel W.** Anything the host encrypts for the GPU on that channel fails on the GPU, which stops the channel. Only the gate test should use it, and only with the Sentry's nonces (`../semaphore-gate`, `--strict`). The driver does not keep other work off it.
- **W is chosen in advance.** The package goes to the driver before any channel exists. On Verda's RTX PRO 6000, release 595.112.07, the gate test's channel was place 8 in every session. A probe round (`../semaphore-gate`, `--probe`) checks it before any nonce is sent.
- **Without a package the hooks do nothing.** The driver derives every key as the stock driver does.
- **Blackwell only.** Hopper keys its channels by engine, from labels; a package has no copy-engine labels, and the driver refuses to derive one.

## What the patch changes in the driver

| File in the driver | Change |
|---|---|
| `src/nvidia/src/kernel/gpu/spdm/spdm_relay.c` | New. Waits for frames, checks them, passes them to the GPU, takes the key or the key package. Also the capture and the delay. |
| `src/nvidia/src/kernel/gpu/spdm/spdm_relay_package.c` | New. Checks a key package and answers the keystore's hooks from it. No calls into the rest of the driver, so that `../sentry/check_keys` compiles it as it is. |
| `kernel-open/nvidia/nv-spdm-relay.c` | New. The device that the relay program talks to. |
| Five headers | New. One is `../sentry/nv_key_package.h`, the package's layout. |
| `src/nvidia/src/kernel/gpu/conf_compute/arch/hopper/conf_compute_keystore_gh100.c` | One `#include`. Nine lines in `confComputeKeyStoreDeriveKey_GH100`: with a key package, the labelled key comes from it. |
| `src/nvidia/src/kernel/gpu/conf_compute/arch/blackwell/conf_compute_keystore_gb100.c` | One `#include`. Seven lines in `confComputeDeriveInitialKeySeed_GB100` and nine in `confComputeKeyStoreDeriveViaChannel_GB100`: with a key package, no first seed, and the first channels' keys from the package. |
| `src/nvidia/src/kernel/gpu/spdm/spdm.c` | One `#include`. Six lines in `spdmStart_IMPL`: the optional delay, then, with the relay on, call it and return. Five lines in `spdmRetrieveExportSecret_IMPL`: with the relay on, return the Sentry's key. |
| `src/nvidia/src/kernel/gpu/spdm/arch/hopper/spdm_gh100.c` | One `#include`. Two calls in `spdmMessageProcess_GH100`: the capture of the frame as it starts, and of the answer as it ends. |
| `src/nvidia/srcs.mk`, `kernel-open/nvidia/nvidia-sources.Kbuild` | Lines to build the new files. |

`apply_to_driver.py` makes these changes. It uses no diff. It stops without writing if an anchor line is missing or if the driver no longer does what the relay relies on. Running it twice is harmless.

## The device

Only root can open `/dev/nvidia-spdm-relay`, and only one program at a time. It exists only while the driver waits.

| Call | What it does |
|---|---|
| `NV_SPDM_RELAY_INFO` | Returns the size of the buffer the GPU shares with the driver. 0x1200 bytes on Hopper and Blackwell. |
| `NV_SPDM_RELAY_EXCHANGE` | One frame to the GPU, and its answer. |
| `NV_SPDM_RELAY_FINISH` | The end, with a 32-byte key or without. |
| `NV_SPDM_RELAY_FINISH_PACKAGE` | The end, with a key package. |

The driver refuses a frame with a wrong header version, an unknown type, or a size field that does not match its length. It does not send such a frame to the GPU, and the relay goes on. It refuses a key or a key package if no session message has passed, and a package that is not well formed.

## The link

The Sentry and the relay program exchange records over TCP. Each record is a 4-byte word and then its bytes. The low 24 bits of the word are the length. The top 8 bits are the kind.

| Kind | Direction | Meaning |
|---|---|---|
| 0 | Both | A frame, in NVIDIA's framing |
| 1 | Sentry to relay | The end, with the 32-byte key for the host |
| 2 | Sentry to relay | The end, with no key |
| 3 | Relay to Sentry | One byte: 0 if the host's driver took it |
| 4 | Sentry to relay | The end, with a key package for the host |

The key, or the key package, crosses the link unencrypted. The relay program listens on 127.0.0.1 only. A real Sentry would send a key only to a host it had attested, over a channel that host alone can read.

## Files

| File | Role |
|---|---|
| `driver/` | The seven files added to the driver; the eighth is `../sentry/nv_key_package.h`. |
| `apply_to_driver.py` | Adds the relay to a driver source tree. |
| `spdm_relayd.c`, `relay_core.c` | The relay program. Plain C, no libraries. `--device` goes through the driver. `--mock` goes straight to a mock GPU. `--capture` also writes every frame to a file. |
| `capture_from_log.py` | Turns the driver's capture lines in the kernel log into a capture file. |
| `test/harness.c` | Runs the three driver files, unchanged, in an ordinary program, against stand-ins for Linux and for the rest of the driver. |
| `build.sh`, `run_relay_tests.sh` | Build and test with no GPU and no kernel. |
| `build_driver.sh`, `load.sh` | For a GPU machine: build the patched driver, and load it with the relay, the capture or the delay on. |
| `hold-stock-driver.conf` | For a confidential VM: keeps NVIDIA's installed modules from loading at boot, so that the patched ones are the first driver. Its header says how to install and undo it. |

## Two smaller modes: capture and delay

Both leave the driver to run its own session, so the GPU starts as it would without the patch. They are for the first hour on a rented machine, before any relay is tried.

| Mode | Registry key | What it shows |
|---|---|---|
| Capture | `RmSpdmCapture=1` | Every frame and the GPU's answer, in hex, in the kernel log. Until the session is set up the frames are in the clear. So it shows what the GPU offers, its certificate chain, and whether it asks the host to prove who it is. |
| Delay | `RmSpdmDelayMs=N` | The session starts N milliseconds late. Raise N until the session fails. That bounds how slow a Sentry may be. |

`capture_from_log.py` puts the log lines back together in the relay program's capture format. It refuses a log with a line missing. `../sentry/check_capture` then checks the captured chain against a profile, offline:

```
sudo dmesg | python3 capture_from_log.py --out capture.txt
check_capture --profile ~/dblv-build/nvidia-profiles/GB202 capture.txt
```

The capture adds two calls to `spdmMessageProcess_GH100`. The frame is written to the log on the way in, because the driver writes the GPU's answer into the same buffer. A capture taken only at the end, as the first version did, showed the answer's bytes in place of the frame's. That was seen on a real GPU. Every Hopper, Blackwell and Rubin GPU reaches its SPDM responder through that function. The installer checks that this is still so. The key never passes through it.

## How to test with no GPU

In Linux or WSL, after `../sentry/build.sh`:

```
./build.sh
./run_relay_tests.sh
```

`build.sh` needs NVIDIA's driver source for a few headers. It uses `DRIVER_DIR`, or fetches release 620.85.02 from GitHub.

## How to run on a GPU machine

Done on Verda, December 11 and 12, 2026 (see "What has been checked"). The tested path is `../docs/05-gpu-session.md`, with the scripts in `../scripts/gpu/`, which do these steps in a working order. In a confidential VM, such as Verda's, two rules apply:

- **Hold the stock driver back, then restart.** The patched modules must be the first driver after a start. After any driver lets go of the GPU, the GPU refuses every driver until the VM restarts. Install `hold-stock-driver.conf` as its header says, then restart the VM from the provider's console. A reboot from inside a confidential VM does not come back.
- **One load per restart.** Each `load.sh` below needs a fresh restart, with the hold in place.

The steps, safest first:

1. **Build.** `./build_driver.sh` fetches the driver source of the installed release, adds the relay, and builds the modules and the relay program. For the gate test of `../semaphore-gate`, build with `WITH_GATE_TEST=1 ./build_driver.sh`.
2. **Put the GPU in confidential-computing mode.** The driver runs an SPDM session only for such a GPU. NVIDIA's `gpu-admin-tools` sets the mode. Outside a confidential virtual machine, add `--force-cc` to every `load.sh` below, or the driver refuses the GPU.
3. **Capture.** `sudo ./load.sh driver-src-VERSION --capture`, then `nvidia-smi`. The GPU should start as usual. Turn the log into a capture, copy it back, and check it with `check_capture` against the chip's profile. This shows whether the Sentry accepts a real GPU's certificates before anything depends on it.
4. **Delay.** `sudo ./load.sh driver-src-VERSION --delay 1000`, then `nvidia-smi`. Raise the delay, one value per restart, until the session fails. A failed session may leave the GPU needing a restart.
5. **Start the relay program and the Sentry first.** On Verda's confidential image the GPU starts the moment `nvidia.ko` loads, and the GPU gives up if its session starts 3 to 5 seconds late. So start `sudo ./spdm_relayd --device`, which waits for the driver, and a watcher that starts the Sentry the moment `/dev/nvidia-spdm-relay` appears. The Sentry connects to 127.0.0.1 port 2324:
   `sentry_nv_test --profile ~/dblv-build/nvidia-profiles/CHIP --no-measurements --no-heartbeat --no-extras --give-host-key --leave-session-open`.
   The GPU's boot firmware does not answer a request for measurements, so `--no-measurements` is needed; NVIDIA's driver asks for neither measurements nor a heartbeat at boot. To run the Sentry on another machine, carry the port over ssh. For the Sentry's nonces in `../semaphore-gate`, add `--key-out FILE`, a test-only step that writes the export master key for `dblv_nonce`. Load the driver with `--gate-test` for that test, from a build with `WITH_GATE_TEST=1`: it switches on `nvidia-uvm`'s built-in tests, and keeps the IV rotation limit of a driver without them, so that the Sentry's table of IVs stays valid.
6. **Load the driver with the relay on.** `sudo ./load.sh driver-src-VERSION` (add `--capture` to log the frames too). The driver reaches the session, the relay program opens its device, the Sentry runs the session and hands over the key, and the GPU starts. `nvidia-smi` should then show it.
7. **Restore.** Outside a confidential VM, `sudo ./load.sh --restore`, or reboot. In a confidential VM neither works: the GPU refuses a second driver, and while the hold is installed `--restore` cannot load the stock driver. Undo the hold as its header says, and restart from the console.

`--capture` goes with the relay too: `--capture --relay`.

## What has been checked

- **The driver code, called directly.** `relay_harness --unit` runs the driver files in an ordinary program and calls the device as the relay program would. 84 checks pass. They cover what the device refuses, a key offered with no session, a session and then a key, a session and then a key package, a GPU that does not answer, a Sentry that never comes, the delay, and the capture's log lines, with the answer written over the frame in one buffer as the stock driver does. With the package: one of the wrong size is refused at the device, one with a wrong magic by the driver; a good one is taken, the driver's key is then all zeros, a SEC2 key comes from the package and is the Sentry's, a key it lacks is an error, channels 0 to 3 get the Sentry's keys but the filler for channel 3's host-to-GPU key, the driver then holds the seed for channel 4, and a new session starts with no package.
- **The chain.** `run_relay_tests.sh` runs the Sentry, the relay program and the mock GPU together: five scenarios with the relay program alone, and eight with the driver files in the chain. 46 checks pass. The driver ends up holding exactly the key the Sentry sent. With `--withhold-channel 8`, the relay program passes on the package the Sentry made, the driver's GSP key is the Sentry's, channel 8 gets the filler, and the package keys channels 0 to 8 and no more. The Sentry and the mock GPU derive the same four keys. A Sentry that does not trust the GPU's certificates gives the host nothing, and the driver gives up on the GPU.
- **The hooks, against NVIDIA's code.** `../sentry/check_keys` compiles NVIDIA's keystore functions twice: as they are, and with the three hooks added by this folder's installer, using its own code. With no package every earlier comparison still passes. With a package withholding channel 0, 1, 8 or 31, every GSP and SEC2 key the release labels, and every channel's key pair, comes out as the Sentry derives it, but the withheld key, which is the filler; and after channel W the seed is the Sentry's. The withheld key, the export master key and every seed up to W's are nowhere in the package. Eight kinds of malformed package are refused. Releases 580.126.09, 595.112.07 and 620.85.02: 2,373 to 2,383 comparisons each, none failed.
- **The package's checks notice mistakes.** Five faults put into copies of `spdm_relay_package.c`, one at a time: the seed not replaced at the withheld channel, channel W's GPU-to-host key given in place of the filler, the channel count not moved on, unused label slots not checked, and the withheld place not range-checked. Each made between 1 and 143 comparisons fail; the last two only after a test for each was added.
- **Captures.** Two more scenarios, with the mock GPU in a real GPU's shape and the Sentry using a test profile. 13 checks pass. A capture from the relay program checks offline against the right profile, and is refused against another root or with a changed length field. In Hopper's shape, the driver code's log lines rebuild into a capture byte for byte the same as the relay program's, and the capture shows the GPU asking for mutual authentication. A log with one line removed is refused.
- **NVIDIA's framing, through the relay.** Every message of a session was also framed by NVIDIA's own functions on its way through the relay program. 20 sent, 20 received, no differences.
- **The checks notice mistakes.** Six deliberate faults were put into copies of the driver files, one at a time: header version not checked, size field not checked, a key accepted with no session, the key not wiped once taken, any user allowed to open the device, an overlong frame not refused. Each made between one and six checks fail. A seventh, a capture that drops the last line of a frame, made five fail.
- **The kernel build.** With the patch applied, the whole driver of release 620.85.02 compiles and links against Ubuntu's 6.8.0-138 kernel headers, with no warnings. `nvidia.ko` contains the relay, the capture and the delay. The first attempt failed on a header that only NVIDIA's SPDM library files may include. That is fixed.
- **The installer.** Run on a fresh copy of release 620.85.02. A second run changes nothing. It refuses a tree patched by an earlier version.
- **A first run on a real GPU: the capture.** On Verda, on December 11, 2026: an RTX PRO 6000 Blackwell Server Edition (GB202) in a confidential VM, release 595.112.07. The patched driver compiled on the VM, loaded as the first driver after boot, and brought the GPU up with the capture on. The boot session was 6 frames each way, in 25.1 ms. The GPU offers SPDM 1.0 and 1.1, ECDSA P-384 and SHA-384, and does not ask the host to prove who it is. Its certificate chain, 1,598 bytes, checked against the GB202 profile. The frames themselves came out wrong, overwritten by the answers in the shared buffer. That is fixed. On a second VM the same day, the fixed capture held the GPU's frames, and passed `check_capture` against the GB202 profile, three times out of three.
- **The relay works on a real GPU.** On Verda, late on December 11, 2026: the same kind of GPU and release. The Sentry, outside the driver, ran the GPU's session through the relay: SPDM 1.1, the certificate chain checked against the GB202 profile, the key exchange, 7 frames each way. The relay device appeared 0.82 seconds after the driver began to load, and the Sentry had finished 0.15 seconds later. It handed over the export master key, the driver took it, a second take was refused, and the GPU started. Then 411,516 rounds of the gate test's step 3 ran on channels keyed from that session, with no fault (`../semaphore-gate`).
- **Every key but one, on a real GPU.** On Verda, December 12, 2026, the same kind of GPU and release. The Sentry ran the session through the relay and handed over a key package withholding channel 8's host-to-GPU key. The driver took it: 14 labelled keys, the package's full set, of which release 595 uses 13; and no export master key. The GPU started. As the driver keyed its channels, its log named the one that got the filler: hardware channel 1 on runlist 13, place 8 in the seed chain, the gate test's channel. Probe rounds on it confirmed both points from the GPU's side: its markers opened with channel 8's GPU-to-host key, and the host's own seal of a test nonce opened only with the filler. Then 200,001 rounds on nonces the Sentry sealed for channel 8 all checked, with no fault, at the same speed as before (`../semaphore-gate`, "The seventh check"). The scripts in `../scripts/gpu/` run a shorter sequence than these recorded sessions.
- **Two lessons from the first tries.** The first started the relay program after the driver had loaded. The GPU had started at once, the driver waited its 300 seconds for a Sentry that was not there, and the GPU stayed down until a restart. The second asked the GPU for signed measurements after the key exchange. The GPU's boot firmware answered seven frames and never the eighth, and the GPU stayed down again. With the order and the options in "How to run on a GPU machine", the third worked.
- **How long the GPU waits: between 3 and 5 seconds.** Same VM, `--delay` with the capture on, one restart for each value:

| Delay before the session | Result |
|---|---|
| 1 s | The session completes, in 24.8 ms. The capture passes. |
| 3 s | The session completes, in 26.6 ms. The capture passes. |
| 5 s | The driver sends its first frame, and no answer comes. The GPU does not start. |
| 10 s | The same. |

In both failures the GPU's security processor shows `0xafafafaf` in its first mailbox, and the driver waits about 50 seconds before giving up. That points to the GPU's firmware, not the driver, as the side that stops waiting. The value is not decoded. So a Sentry must begin within about 3 seconds of the moment the driver would. Whether the firmware also limits the wait for each later frame is not known: the delay comes only before the first.
- **Releases 580.126.09 and 595.112.07 too.** The installer applies to both, after one of its checks was loosened to accept a placeholder function whose generated name differs between releases. Each whole driver then compiles with the relay in it. Its only warnings are in NVIDIA's own files.
- **With the key-package hooks, on all three releases.** On fresh copies of releases 580.126.09, 595.112.07 and 620.85.02, the installer adds the three keystore hooks along with the rest, and the gate test's installer applies after it. Each whole driver then compiles and links against Ubuntu's 6.8.0-138 headers, with no warning in the relay's files, the gate test, or the hooked files of NVIDIA's.
- **`build_driver.sh` and `load.sh` on a real GPU.** On Verda, December 11 and 12, 2026, `build_driver.sh` built the driver on the VM (with `WITH_GATE_TEST=1` for the gate test), and `load.sh` loaded it with `--relay --capture --gate-test`, with `--capture` alone, and with `--delay` and `--capture`. `load.sh`'s options were also checked on their own for the right registry keys.
- **Nothing else broke.** The Sentry's earlier tests still pass: 19 scenarios against the mock GPU, 12 against DMTF's emulator, and the key comparisons.

## What has not been checked

- **Other work on the withheld channel.** The driver may use the gate test's channel for its own copies. Any of them that the CPU encrypts would fail on the GPU. On an idle VM nothing did, in the sessions with the key withheld. Under load it has not been tried.
- **The relay on other GPUs.** It has run only on Blackwell (GB202). Hopper's boot firmware also asks the host to prove who it is, which the Sentry does with the driver's requester key; that has run only against the mock GPU.
- **A Sentry's session from another machine.** The Sentry ran the SPDM session on the GPU's own VM. Its live rounds have run from another machine (`../semaphore-gate`, "The real GPU from another machine"), but not the session. Over a network the session takes longer, frame by frame, and how long the GPU waits between frames is not known (below).
- **How long the GPU waits for each frame.** The wait before the first frame is between 3 and 5 seconds on Blackwell (GB202). The wait between frames, which a relay lengthens, is not known. Nor is either on Hopper.
- **The driver's locks.** The driver holds its main lock while it waits for the Sentry. Everything else in the driver waits behind it, for every GPU in the machine. Whether anything in the kernel objects to a wait of minutes is not known.
- **Confidential-computing mode outside a confidential VM.** Whether `--force-cc` is enough there is not known. In a confidential VM, the patched modules must be the first driver after boot: after an unload the GPU refuses every driver, even the stock one, until the VM restarts. `hold-stock-driver.conf` holds the stock driver back.
- **`load.sh --restore`, `--timeout` and `--force-cc`.** Not checked on a GPU.
- **The capture on Hopper.** It has run only on Blackwell (GB202).
- **The delay's effect.** The driver holds its main lock while it waits, as for the relay.

## Limits of this version

- **Boot only.** The relay runs while the GPU's boot firmware waits. After that the driver reaches the GPU's SPDM responder another way, which is not relayed. The Sentry cannot use its session once the GPU has booted, so it must not try to end it.
- **The driver has no session of its own.** Anything in it that asks the GPU for measurements or certificates will fail. That includes the attestation report that NVIDIA's tools request.
- **One GPU at a time.**
- **Frames up to 0x1200 bytes.** That is the buffer on Hopper and Blackwell. Rubin's is larger, and the link would need its limit raised.
