# Security Policy

## Threat Model & Guest Isolation Disclaimer

**Xemu Symphony is a video game preservation emulator, not a security sandbox.**

Xemu and Xemu Symphony are built on top of a heavily customized version of QEMU originally designed for server virtualization, modified extensively for Original Xbox hardware compatibility and real-time audio/graphics performance rather than multi-tenant isolation. You should **assume that running untrusted or maliciously crafted `.xbe` executables, disc images (`.xiso`/`.iso`), or BIOS dumps can result in guest-to-host escape and arbitrary code execution on the host system.**

Only run software dumps and firmware from trusted sources. Do not deploy Xemu Symphony as an isolation boundary for untrusted binaries.

---

## Supported Versions & Maintenance Status

Xemu Symphony (`release3`) is feature-complete and operates in **automated maintenance mode**. Rolling Canary builds (`canary-rolling`) automatically track and merge non-conflicting updates from upstream `xemu-project/xemu` via GitHub Actions CI.

| Branch / Release | Status | Security Fixes |
| :--- | :--- | :--- |
| `master` / `canary-rolling` | Automated maintenance | Tracked automatically from upstream Xemu; MCPX/ACI fixes as needed |
| `release3` | Latest stable release | Supported for MCPX APU & AC'97 regressions |
| `release1`, `release2`, Alphas, Betas | End of life | Unsupported |

---

## Reporting a Vulnerability (Scope Routing)

Because this repository is a downstream audio-focused fork, please route security reports to the project that owns the affected code:

### 1. In Scope for Xemu Symphony (Audio Subsystem Only)
Reports limited strictly to the following directories belong in this repository:
* `hw/xbox/mcpx/` (MCPX APU, Voice Processor, Motorola DSP56362 GP/EP cores, DSP DMA, ACI)
* `hw/audio/ac97*` (AC'97 Bus Master DMA modifications)

To report an audio-subsystem memory-safety bug or security issue, use GitHub's **Private Vulnerability Reporting** under the **Security -> Advisories** tab on this repository (or open a standard GitHub Issue if the bug is a non-sensitive crash or out-of-bounds assertion).

### 2. Out of Scope (Report Directly Upstream)
All other subsystems are inherited from upstream Xemu and QEMU and are **not** maintained independently in this fork:
* **NV2A GPU, x86 TCG/FPU, USB/XID, Networking, Storage, UI, and general Xbox emulation:** Report directly to upstream [xemu-project/xemu](https://github.com/xemu-project/xemu/security).
* **Core QEMU hypervisor, TCG, QAPI, and device-model infrastructure:** Report to the [QEMU Security Response Team](https://www.qemu.org/contribute/security-process/).

Once patched upstream, fixes automatically flow into Xemu Symphony's `canary-rolling` builds.