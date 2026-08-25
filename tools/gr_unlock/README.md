# GR Unlock for CMP 90HX / 70HX

Enable the Graphics (GR) engine — 3D rasterization, display output,
OpenGL / Vulkan / CUDA graphics APIs — on NVIDIA CMP 90HX (`10de:220d`)
and CMP 70HX (`10de:248a`) by patching NVIDIA's closed-source driver
610.43.02 kernel blob.

CMP 90HX can also take a **hardware permissive pass** before the patched
driver attaches. That path follows NVPermissive (GreenDamTan/RainCandyTech):
open GA102 PLM, write SM_SPD (`SS0`/`SS1`) and GFX speed overrides, then
bring up GR via SEC2/ACR/FECS. The Windows port of the same core is a UEFI
application; on Linux the same SysV ELF core runs in userspace below 2 GiB
with a small helper module for BAR/DMA/SBR.

## Scope

- **Applies to**: CMP 90HX, CMP 70HX (GA102 silicon; same die family
  as RTX 3080 Ti / RTX 3090). The NVPermissive helper is **90HX /
  `10de:220d` only**.
- **Does not apply to**: CMP 170HX (GA100 silicon; no display engine
  in hardware, cannot be software-unlocked)
- **Driver version supported**: NVIDIA 610.43.02 only
  (`NVIDIA-Linux-x86_64-610.43.02.run`)

The main cmpunlocker project (open-driver 170HX unlock) and this tool
are independent driver installs.  They cannot coexist on the same host:
- 170HX: use the open-driver cmpunlocker main path.
- 90HX / 70HX GR unlock: use this tool with the closed 610.43.02
  driver.

## Two parts (90HX)

Linux NVPermissive is two pieces. This tree now matches that split:

1. **Hardware pass** (`run_90hx_nvperm.sh`) — `compute -> dual SBR ->
   graphics -> dual SBR -> gr-reset -> dual SBR -> gr-acr`. Writes
   SM issue-rate overrides and bootstraps GR **before** nvidia owns
   the device. State is lost on power-off.
2. **Driver pass** (`install_gr_unlock.sh`) — CPU-side RM byte patches
   plus `EnableGpuFirmware=0` and `nvidia_drm.modeset=N`, so GSP-RM
   does not throw the GR bit away on attach.

Part 2 without part 1 is the original GreenDamTan-style GR unlock
(graphics APIs, SM still at CMP rates). Part 1 is what actually tries
to restore SM throughput. The nvidia attach hand-off can still clobber
pre-written SS0/SS1; treat part 1 as experimental until you compare a
short CUDA/graphics benchmark against the locked baseline.

Not implemented (same as the UEFI Windows port): persistent PCIe Gen2,
NVENC/NVDEC/RT unlock, Secure Boot signing of the helper module.

## How the driver pass works

The stock closed driver refuses to bring up the Graphics engine on
CMP-branded SKUs.  The GR-related property in `pGpu` (offset
`0x4360`, bit `0x1000`) is read/writable through internal accessor
functions but is left cleared for CMP.

This tool patches three sites in `kernel/nvidia/nv-kernel.o_binary`:

| Site | Location | What changes |
|---|---|---|
| 1 | `_nv029797rm+0x4` (7 bytes) | Function prologue redirected to an appended code cave that forces GR-enable bit 12 on before falling through. |
| 2 | `_nv032289rm+0x8d` (6 bytes) | Conditional `je` → unconditional `jmp` so a downstream branch always follows the GR-enabled path. |
| 3 | `_nv031940rm+0x4` (5 bytes) | Entire body replaced with `xor eax,eax; inc eax; ret` — this predicate always returns 1 (GR present). |

A 124-byte code cave is appended to `.text` implementing the read /
OR / write / verify / return-jump sequence.

The patch is functionally identical to dm's *GreenDamTan* reference
build.  Byte content of the three patch sites and the 124-byte code
cave is bit-for-bit equal; we deliberately do not add the five
`nv610_gr_*` symbols to `.symtab` (they are debug decoration, not
required for the runtime behavior), so the output file's MD5 differs
from the reference.

## Usage

One-shot on the GPU host (patch + install driver, enable boot unlock, ask to reboot):

```bash
sudo ./install_90hx.sh
sudo ./install_90hx.sh --force-sbr --yes
```

The stock `NVIDIA-Linux-x86_64-610.43.02.run` is fetched from NVIDIA into
`vendor/` on first use (~440 MiB, SHA-256 pinned). It is not committed.
Pass a local `.run` path if you already have the file.

After reboot, `cmp90hx-nvperm.service` runs `full` by itself. Remove with:

```bash
sudo ./remove_90hx.sh                 # service + helper only
sudo ./remove_90hx.sh --purge-driver  # also nvidia-uninstall
```

Manual two-step path (no boot service):

```bash
# 1. Download the stock 610.43.02 driver from NVIDIA:
#    https://us.download.nvidia.com/XFree86/Linux-x86_64/610.43.02/NVIDIA-Linux-x86_64-610.43.02.run

# 2. Patch it and stage a patched installer directory.
#    --with-nvperm also fetches the pinned NVPermissive core.
sudo ./install_gr_unlock.sh --with-nvperm /path/to/NVIDIA-Linux-x86_64-610.43.02.run

# 3. Install per the tool's instructions, then reboot.

# 4. On the GPU host, with a second display GPU/iGPU:
sudo ./run_90hx_nvperm.sh inspect
sudo ./run_90hx_nvperm.sh full
```

`inspect` is the default and still unbinds `10de:220d` so the helper
can map BAR0. Photograph the log: one `10de:220d`, GA102 BOOT0, BAR0,
BAR1, upstream bridge, and `SM_SPD SS0/SS1` readout.

`full` takes several minutes (dual SBR with 8s settle). On success do
**not** power off. The script rebinds the device to whichever driver
had it (usually `nvidia`).

In addition to the three RM byte patches above, `install_gr_unlock.sh`
also flips two source-level defaults in the extracted driver tree so
the patched CPU-side path is the one that actually runs at init:

- `kernel/nvidia/nv-reg.h` — `EnableGpuFirmware` default is changed
  from `NV_REG_ENABLE_GPU_FIRMWARE_DEFAULT_VALUE` (0x12, GSP on for
  GA102) to `NV_REG_ENABLE_GPU_FIRMWARE_MODE_DISABLED` (0).  With
  GSP on, GR-enable is decided by signed GSP-RM ucode on the card
  and the .o_binary patch is a no-op.
- `kernel/nvidia-drm/nvidia-drm-os-interface.c` —
  `nv_drm_modeset_module_param` default is changed from `true` to
  `false`, so nvidia-drm's atomic modeset does not take over the
  init ordering the code cave hooks into.

Both changes are guarded on exact-string matches against the 610.43.02
sources; if NVIDIA ships different wording the installer aborts rather
than silently skipping.

## After install: known caveats

1. **`NVreg_EnableGpuFirmware=0` and `nvidia_drm.modeset=N` are now the
   compile-time defaults.**  Verify after the driver loads:
   ```bash
   cat /sys/module/nvidia/parameters/NVreg_EnableGpuFirmware   # expect 0
   cat /sys/module/nvidia_drm/parameters/modeset               # expect N
   ```
   Either default can still be overridden at load time by a
   kernel-cmdline (`nvidia.NVreg_EnableGpuFirmware=1`,
   `nvidia-drm.modeset=1`) or `/etc/modprobe.d/*` entry.  If a distro
   ships one of those, remove it and rebuild the initramfs; otherwise
   the GR unlock is a no-op.

2. **Do not mix with the main cmpunlocker driver.**
   The main cmpunlocker path uses `nvidia-open` (open-gpu-kernel-modules)
   which does not contain the GR gate we patch here — the closed driver
   is a different codebase.  Uninstall one before installing the other.

3. **Reboot, don't rmmod/modprobe.**
   Like the main cmpunlocker path, this driver's boot-time state matters.
   The nvperm helper is the exception: it unbinds only the 90HX, runs,
   and rebinds. A full nvidia unload is not required if another NVIDIA
   GPU is driving the console.

4. **SBR is fail-closed.** `nvperm_host.ko` refuses a secondary-bus
   reset if storage or network functions share the 90HX's PCI bus,
   unless you pass `--force-sbr`. A bad SBR can hang the fabric until
   a full power-off.

5. **No video outputs on stock 90HX boards.** 3D still needs an iGPU
   or a second GPU to light a monitor.

## Files

- `install_90hx.sh` — one-shot: fetch stock 610.43.02 if needed,
  patch/install it, install the helper under `/opt/cmp90hx-gr-unlock`,
  enable `cmp90hx-nvperm.service`, prompt to reboot.
- `vendor/fetch-driver.sh` — checksum-pinned download of the official
  `NVIDIA-Linux-x86_64-610.43.02.run` (~440 MiB). Not committed.
- `remove_90hx.sh` — disable the service and delete the helper.
  `--purge-driver` also runs `nvidia-uninstall`.
- `systemd/cmp90hx-nvperm.service` — oneshot after udev/nvidia;
  timeout 15 minutes for dual-SBR.
- `patch_gr_unlock.py` — Python patcher for `nv-kernel.o_binary`.
  Standalone, no dependencies outside the stdlib.  Run with
  `python3 patch_gr_unlock.py <stock.o_binary> <output.o_binary>`.
- `install_gr_unlock.sh` — one-shot wrapper: extracts the given
  `.run`, invokes the patcher on the extracted blob, optionally
  fetches the NVPermissive core (`--with-nvperm`), repacks (or
  stages a directory to install from).
- `run_90hx_nvperm.sh` — GPU-host wrapper: fetch/verify core, build
  `nvperm_run` + `nvperm_host.ko`, unbind `10de:220d`, run inspect/full,
  rebind. `--boot` is what the systemd unit calls.
- `nvperm/` — userspace ELF loader, ioctl ABI, and the BAR/DMA/SBR
  helper module. The upstream `nvpermissive-core.o` is checksum-pinned
  and **not** stored in git (`nvperm/fetch-core.sh`).

## Credits

The reverse-engineered patch this tool re-implements is *GreenDamTan*
by dm, distributed as a patched `.run`.  This tool packages the same
byte-level change as a source-in-repo patcher, so the origin of every
patched byte is auditable and the toolchain is self-contained.

The hardware permissive core is NVPermissive by GreenDamTan/RainCandyTech
(`nvpermissive-dist-380bdf3`). The Linux host here is a new wrapper;
review upstream licensing before redistributing a binary that embeds
that core.
