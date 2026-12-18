# Security

This project works with NVIDIA's confidential-computing keys, on GPUs its authors rented. It re-derives the GPU's channel keys from NVIDIA's open-source driver, and withholds one of them from the host. Nothing in it weakens the protection confidential computing gives; the host ends up with less, not more.

## Reporting a problem

If you find a problem that could weaken a real system, for example in NVIDIA's driver or firmware, or in how a Sentry would check a GPU, please **do not open a public issue**. Use GitHub's private vulnerability reporting for this repository (the "Report a vulnerability" button under the Security tab), and allow time for a fix before publishing.

Problems in NVIDIA's products should also go to NVIDIA's Product Security team: https://www.nvidia.com/en-us/security/

## Test-only parts

Some steps exist only for testing, and must never be used on a machine that matters:

- `sentry_nv_test --key-out` writes the session's export master key to a file.
- `sentry_nv_test --give-host-key` hands the host every key.
- The patched driver accepts its keys from whoever runs the relay.
